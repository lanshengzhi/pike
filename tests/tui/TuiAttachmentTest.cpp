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
TEST_CASE("TUI preserves the editor during delayed attachment startup") {
  TempDir tmp;
  const std::string path = tmp.Path() + "/late.pdf";
  WriteFile(path, "%PDF-1.4\n%%EOF\n");
  DelayedOpen lease{path};
  REQUIRE(lease.Hold());
  tui::TuiOptions opts;
  opts.initial_positionals = {"@" + path, "inspect"};
  TuiHarness tui{{}, opts};
  REQUIRE(tui.WaitUntil([&] { return lease.ReaderWaiting(); }));
  tui.Type("my draft");
  tui.Type("\r");
  REQUIRE(lease.Release());
  tui.WaitSettled("mock reply");
  CHECK(tui.vt.Contains("my draft"));
  CHECK(tui.channel->Snapshot().prompt_runs == 1U);
}

TEST_CASE("TUI reports a missing startup attachment as a usage error") {
  TempDir tmp;
  tui::TuiOptions opts;
  opts.initial_positionals = {"@" + tmp.Path() + "/missing.pdf"};
  TuiHarness tui{{}, opts};
  REQUIRE(tui.WaitUntil([&] { return tui.vt.ExitCode().has_value(); }));
  CHECK(tui.vt.ExitCode() == 2);
}
}  // namespace
