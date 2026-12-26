#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include "pike/session/ReadModel.hpp"
#include "pike/tui/TuiApp.hpp"

namespace interrupt_queue_test {

using pike::session::SessionStatus;
using pike::test::TuiHarness;

TEST_CASE("TuiSession: Ctrl+C gives queued prompts back to the editor") {
  pike::tui::TuiOptions options;
  options.tui_mode = "fullscreen";
  TuiHarness h{{pike::test::sse::BashTurn("slow", R"({"command":"sleep 10"})"),
                pike::test::sse::ChatTurn("never")},
               options,
               100,
               28};
  h.SubmitLine("start slow tool");
  REQUIRE(h.WaitUntil([&] {
    return h.channel->Snapshot().status == SessionStatus::kRunning &&
           h.vt.Contains("sleep 10");
  }));
  h.SubmitLine("steer first");
  REQUIRE(h.WaitUntil(
      [&] { return h.channel->Snapshot().queued_prompts.size() == 1U; }));
  h.Type("draft second");

  h.Type("\x03");
  REQUIRE(h.WaitUntil([&] { return h.channel->Snapshot().turn_settled(); }));
  CHECK(h.channel->Snapshot().queued_prompts.empty());
  CHECK_FALSE(h.vt.Contains("Steering: steer first"));
  CHECK(h.vt.Contains("steer first"));
  CHECK(h.vt.Contains("draft second"));
}

}  // namespace interrupt_queue_test
