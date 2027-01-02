#include "DelayedOpen.hpp"
#include "TestDsl.hpp"
#include "pike/tui/TuiApp.hpp"

#include <string>

namespace {
using namespace pike;
using namespace pike::test;

TEST_CASE("TUI interrupts startup while an attachment open waits") {
  TempDir tmp;
  const std::string path = tmp.Path() + "/late.pdf";
  WriteFile(path, "%PDF-1.4\n%%EOF\n");
  DelayedOpen lease{path};
  REQUIRE(lease.Hold());
  tui::TuiOptions opts;
  opts.initial_positionals = {"@" + path, "inspect", "follow up"};
  TuiHarness tui{{}, opts};
  REQUIRE(tui.WaitUntil([&] { return lease.ReaderWaiting(); }));
  tui.Type("\x03");
  CHECK(tui.vt.Contains("aborted"));
  tui.SubmitAndWait("new prompt", "mock reply");
  CHECK(tui.channel->Snapshot().prompt_runs == 1U);
  REQUIRE(lease.Release());
}
}  // namespace
