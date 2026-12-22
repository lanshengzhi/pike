#include "ImageTestData.hpp"
#include "TestDsl.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using pike::tools::ToolPipeline;

[[nodiscard]] std::string ExtractEmbeddedSessionJson(std::string_view html) {
  constexpr std::string_view kOpen =
      R"(<script id="session-data" type="application/json">)";
  const std::size_t start = html.find(kOpen);
  REQUIRE(start != std::string_view::npos);
  const std::size_t content_start = start + kOpen.size();
  const std::size_t end = html.find("</script>", content_start);
  REQUIRE(end != std::string_view::npos);
  auto decoded = Base64Decode(html.substr(content_start, end - content_start));
  REQUIRE(decoded.has_value());
  return std::move(*decoded);
}

void CheckContains(std::string_view haystack,
                   std::initializer_list<std::string_view> needles) {
  for (const std::string_view needle : needles) {
    INFO("missing needle: " << needle);
    CHECK(haystack.find(needle) != std::string_view::npos);
  }
}

}  // namespace

TEST_CASE(
    "SessionHtmlExport: auto-dispatches .jsonl vs HTML and embeds branch "
    "data") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  REQUIRE(pipe.RegisterTool(MakeStaticDynamicTool("old_tool", "ok",
                                                  tools::ToolExposure::kDirect))
              .has_value());

  const std::string edit_path = ws.Path() + "/sample.txt";
  WriteFileWithParents(edit_path, "a\n");
  const std::string edit_args =
      json::QuoteString(edit_path) +
      R"(,"edits":[{"old_text":"a","new_text":"b"}]})";
  auto rt = ModelRuntime::CreateMock(
      {.turns = {
           ToolTurn({ReasoningDelta{.text = "plan the edit"},
                     TextDelta{.text = "I will edit and list."},
                     MakeToolCall("c1", "edit", "{\"path\":" + edit_args, 0),
                     BashCall("c2", "printf hello")}),
           TextTurn("done"),
           TextTurn("changed"),
       }});
  auto c = OpenDurableSession(loop, rt, pipe,
                              SessionOpenSpec::New("html-export", sdir.path()),
                              {.model = "mock-model"});

  std::vector<SessionExported> exported;
  auto sub = OnPatch<SessionExported>(
      *c, [&](const SessionExported& ev) { exported.push_back(ev); });

  REQUIRE(PromptSync(loop, *c, "hello </script><script>alert(1)</script> world")
              .has_value());
  REQUIRE(c->Submit(SetSessionName{.name = "html-export"}).has_value());
  std::string assistant_record_id;
  for (const auto& rec : c->Snapshot().records) {
    if (std::holds_alternative<AssistantTurnRecord>(*rec.record)) {
      assistant_record_id = rec.id;
    }
  }
  REQUIRE(c->Submit(SetEntryLabel{.target_id = assistant_record_id,
                                  .label = "important"})
              .has_value());

  SUBCASE("branch tool changes export additions and withdrawals") {
    REQUIRE(pipe.UnregisterTool("old_tool"));
    pipe.ReloadDefaultTools(std::vector<std::string>{"+ls"});
    REQUIRE(PromptSync(loop, *c, "new selection").has_value());
    REQUIRE(c->Submit(ExportSession{}).has_value());
    REQUIRE(exported.size() == 1);
    const auto data =
        ExtractEmbeddedSessionJson(ReadFile(exported[0].output_path));
    const auto doc = json::ParseDoc(data);
    REQUIRE(doc.has_value());
    auto entries = doc->Root().Find("entries").ArrayIter();
    bool found = false;
    while (entries.Next()) {
      const auto msg = entries.Value().Find("message");
      if (!msg.Find("toolsRemoved").Size()) continue;
      CHECK(msg.Find("toolsRemoved").Size() == 1);
      CHECK(msg.Find("toolsRemoved").At(0).GetString("name") == "old_tool");
      CHECK(msg.Find("toolsAdded").Size() == 1);
      CHECK(msg.Find("toolsAdded").At(0).GetString("name") == "ls");
      found = true;
    }
    CHECK(found);
  }
  SUBCASE("empty path writes default HTML in cwd and escapes script tags") {
    REQUIRE(c->Submit(ExportSession{}).has_value());
    REQUIRE(exported.size() == 1);
    CHECK(exported[0].format == "html");
    const std::string path = exported[0].output_path;
    CHECK(std::filesystem::path{path}.parent_path() == ws.Path());
    CHECK(std::filesystem::path{path}.extension() == ".html");

    const std::string html = ReadFile(path);
    CheckContains(html, {"<!DOCTYPE html>", "--userMessageBg: #3c3c3c;",
                         "--body-bg: #242424;", "--container-bg: #2a2a2a;",
                         "--info-bg: #313131;", "hljs.highlight("});
    for (const std::string_view placeholder :
         {"{{CSS}}", "{{JS}}", "{{SESSION_DATA}}", "{{THEME_VARS}}",
          "{{MARKED_JS}}", "{{HIGHLIGHT_JS}}"}) {
      CHECK(html.find(placeholder) == std::string::npos);
    }
    CHECK(html.find("</script><script>alert(1)</script>") == std::string::npos);

    const auto doc = json::ParseDoc(ExtractEmbeddedSessionJson(html));
    REQUIRE(doc.has_value());
    const json::View root = doc->Root();
    CHECK(root.Find("header").GetString("id").value_or("") ==
          c->Snapshot().session_id);
    CHECK(root.Find("header").GetString("cwd").value_or("") == ws.Path());

    bool found_system = false;
    bool found_user = false;
    bool found_tool_diff = false;
    bool found_bash = false;
    bool found_thinking = false;
    auto entries = root.Find("entries").ArrayIter();
    while (entries.Next()) {
      const json::View entry = entries.Value();
      if (entry.GetString("type") != "message") continue;
      const json::View msg = entry.Find("message");
      const std::string role{msg.GetString("role").value_or("")};
      if (role == "system") {
        CHECK(msg.Find("toolsAdded").Size() > 0);
        found_system = true;
      } else if (role == "user") {
        CHECK(msg.Find("content").At(0).GetString("text").value_or("") ==
              "hello </script><script>alert(1)</script> world");
        found_user = true;
      } else if (role == "assistant") {
        auto blocks = msg.Find("content").ArrayIter();
        while (blocks.Next()) {
          const json::View block = blocks.Value();
          if (block.GetString("type") == "thinking") found_thinking = true;
          if (block.GetString("type") == "toolCall") {
            CHECK(block.Find("arguments").IsObject());
          }
        }
      } else if (role == "toolResult") {
        const json::View details = msg.Find("details");
        if (msg.GetString("toolName") == "edit") {
          CHECK(details.GetString("diff").has_value());
          CHECK(details.GetInt64("firstChangedLine").value_or(0) > 0);
          found_tool_diff = true;
        } else if (msg.GetString("toolName") == "bash") {
          CHECK(details.GetInt64("exitCode").value_or(-1) == 0);
          found_bash = true;
        }
      }
    }
    CHECK(found_system);
    CHECK(found_user);
    CHECK(found_tool_diff);
    CHECK(found_bash);
    CHECK(found_thinking);
  }

  SUBCASE("explicit html, extensionless, and jsonl paths") {
    REQUIRE(c->Submit(ExportSession{.output_path = "out.html"}).has_value());
    REQUIRE(c->Submit(ExportSession{.output_path = "out-page"}).has_value());
    REQUIRE(c->Submit(ExportSession{.output_path = "out.jsonl"}).has_value());
    REQUIRE(exported.size() == 3);
    CHECK(exported[0].format == "html");
    CHECK(ReadFile(exported[0].output_path).starts_with("<!DOCTYPE html>"));
    CHECK(exported[1].format == "html");
    CHECK(ReadFile(exported[1].output_path).starts_with("<!DOCTYPE html>"));
    CHECK(exported[2].format == "jsonl");
    CHECK(ReadFile(exported[2].output_path).find("\"type\":\"session\"") !=
          std::string::npos);
  }

  SUBCASE("forced format overrides suffix") {
    REQUIRE(c->Submit(ExportSession{
                          .output_path = "forced.html",
                          .format = ExportSessionFormat::kJsonl,
                      })
                .has_value());
    REQUIRE(exported.size() == 1);
    CHECK(exported[0].format == "jsonl");
    CHECK(ReadFile(exported[0].output_path).find("\"type\":\"session\"") !=
          std::string::npos);

    REQUIRE(c->Submit(ExportSession{
                          .output_path = "forced.jsonl",
                          .format = ExportSessionFormat::kHtml,
                      })
                .has_value());
    REQUIRE(exported.size() == 2);
    CHECK(exported[1].format == "html");
    CHECK(ReadFile(exported[1].output_path).starts_with("<!DOCTYPE html>"));
  }
}

TEST_CASE("SessionHtmlExport: custom theme colors and media attachments") {
  EventLoop loop;
  TempDir ws;
  SessionHarness h{{.turns = {TextTurn("ok")}}, "html-theme"};

  MediaBlobStore blobs{ws.Path() + "/data"};
  const std::string png_bytes = MakeMinimalPng(10, 20);
  const auto ref = blobs.StoreBytes(
      std::span<const std::uint8_t>{
          reinterpret_cast<const std::uint8_t*>(png_bytes.data()),
          png_bytes.size()},
      "shot.png");
  REQUIRE(ref.has_value());

  SessionCoordinator::Config cfg{.model = "mock-model"};
  cfg.data_dir = ws.Path() + "/data";
  auto c = OpenInMemorySession(loop, h.models, h.pipeline, "html-media", cfg);
  REQUIRE(
      SubmitPromptAndWait(
          loop, *c,
          SubmitPrompt{
              .prompt = "look at this",
              .attachments = {AttachmentInput{
                  .data = Base64Encode(std::span<const std::uint8_t>{
                      reinterpret_cast<const std::uint8_t*>(png_bytes.data()),
                      png_bytes.size()}),
                  .mime_type = "image/png",
                  .filename = "shot.png",
              }},
          })
          .has_value());

  ExportSessionTheme theme;
  theme.colors["userMessageBg"] = "#ffffff";
  theme.colors["accent"] = "#112233";
  theme.page_bg = "#101010";

  std::optional<SessionExported> exported;
  auto sub = OnPatch<SessionExported>(
      *c, [&](const SessionExported& ev) { exported = ev; });
  REQUIRE(c->Submit(ExportSession{
                        .output_path = "themed.html",
                        .theme = std::move(theme),
                    })
              .has_value());
  REQUIRE(exported.has_value());

  const std::string html = ReadFile(exported->output_path);
  CheckContains(html, {"--userMessageBg: #ffffff;", "--accent: #112233;",
                       "--body-bg: #101010;", "--container-bg: #ffffff;"});
  const auto doc = json::ParseDoc(ExtractEmbeddedSessionJson(html));
  REQUIRE(doc.has_value());
  auto entries = doc->Root().Find("entries").ArrayIter();
  bool found_image = false;
  while (entries.Next()) {
    const json::View entry = entries.Value();
    if (entry.GetString("type") != "message") continue;
    const json::View msg = entry.Find("message");
    if (msg.GetString("role") != "user") continue;
    auto blocks = msg.Find("content").ArrayIter();
    while (blocks.Next()) {
      const json::View block = blocks.Value();
      if (block.GetString("type") == "image") {
        CHECK(block.GetString("mimeType").value_or("") == "image/png");
        CHECK(Base64Decode(block.GetString("data").value_or("")).value_or("") ==
              png_bytes);
        found_image = true;
      }
    }
  }
  CHECK(found_image);
}

TEST_CASE("SessionHtmlExport: rejects empty session HTML export") {
  EventLoop loop;
  TempDir ws;
  SessionHarness h{{.turns = {TextTurn("unused")}}, "html-empty"};
  auto c = OpenInMemorySession(loop, h.models, h.pipeline, "html-empty",
                               {.model = "mock-model"});
  const std::string out = ws.Path() + "/empty.html";
  const auto res = c->Submit(ExportSession{.output_path = out});
  REQUIRE_FALSE(res.has_value());
  CHECK(res.error().message.find("Nothing to export yet") != std::string::npos);
  CHECK_FALSE(std::filesystem::exists(out));
}
