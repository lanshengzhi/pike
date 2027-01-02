#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "pike/support/OffloadPool.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace submission_property {
using namespace pike;
using namespace pike::session;
using namespace pike::test::property;

// Between loop pumps the first media submission is a barrier. Earlier text
// completes immediately. The model tracks only replies and their order.
std::optional<std::string> Run(EventLoop& loop, tools::ToolPipeline& pipeline,
                               OffloadPool& pool, const std::string& path,
                               const std::vector<char>& ops) {
  test::ManualStreamRuntime runtime;
  auto session = test::OpenInMemorySession(
      loop, runtime.Runtime(), pipeline, "submission-property",
      {.model = "mock-model", .offload_pool = &pool});
  std::vector<std::string> expected, replies, waiting;
  auto settle = [&](bool cancel) {
    for (const auto& item : waiting) {
      expected.push_back(cancel ? item.substr(0, item.size() - 1) + "c" : item);
    }
    waiting.clear();
  };
  for (std::size_t i = 0; i < ops.size(); ++i) {
    const char op = ops[i];
    if (op == 'i' || op == 'x') {
      settle(true);
      if (op == 'x') {
        session.reset();
        break;
      }
      if (!session->Submit(InterruptRun{.clear_user_queue = true}))
        return "interrupt failed";
    } else if (op == 'p') {
      settle(false);
      if (!test::PumpUntil(loop,
                           [&] { return !session->HasPendingSubmission(); }))
        return "missing reply";
    } else {
      const std::string id = std::to_string(i);
      SubmitPrompt prompt{.prompt = id};
      if (op != 't')
        prompt.attachments.push_back(
            {.path = op == 'm' ? path : path + ".missing"});
      auto& target = waiting.empty() && op == 't' ? expected : waiting;
      target.push_back(id + (op == 'e' ? "e" : "s"));
      session->SubmitPromptAsync(std::move(prompt), [&, id](Status status) {
        replies.push_back(id + (status ? "s"
                                : status.error().code == ErrorCode::kCancelled
                                    ? "c"
                                    : "e"));
      });
    }
    if (replies != expected ||
        session->HasPendingSubmission() != !waiting.empty()) {
      return "wrong reply or pending state after operation " +
             std::to_string(i);
    }
  }
  settle(true);
  session.reset();
  if (replies != expected)
    return "destruction failed to settle each submission once";
  return std::nullopt;
}

TEST_CASE(
    "Property: attachment submissions settle in order across faults and "
    "cancellation") {
  EventLoop loop;
  test::TempDir tmp;
  const std::string path = tmp.Path() + "/input.pdf";
  test::WriteFile(path, "%PDF-1.4\n%%EOF\n");
  auto pool = OffloadPool::Create(loop);
  REQUIRE(pool.has_value());
  tools::ToolPipeline pipeline{loop, {.workspace_root = tmp.Path()}};
  const std::vector<char> alphabet{'m', 't', 'e', 'p', 'i', 'x'};
  const Property<char> property{
      .generate = [&](Rng& rng) { return alphabet[rng.Below(6)]; },
      .run =
          [&](const std::vector<char>& ops) {
            return Run(loop, pipeline, **pool, path, ops);
          },
      .print = [](char op) { return std::string(1, op); }};
  Check(property, {.runs = 100, .max_ops = 15});
  CheckExhaustive(property, alphabet, Bound{.depth = 3}, {'m'});
}
}  // namespace submission_property
