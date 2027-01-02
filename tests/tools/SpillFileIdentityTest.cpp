#include "PropertyTest.hpp"
#include "SpillTestSupport.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/tools/HookOutputSpill.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <csignal>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spill_file_identity_test {

using namespace pike;
using namespace pike::test;
using namespace pike::test::property;
using pike::tools::BudgetHookAdditionalContext;
using pike::tools::HookOutputSpillContext;
using pike::tools::ToolCallRequest;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;

constexpr std::string_view kHookMarkerAnchor = "full output in ";
constexpr std::string_view kBashSessionId = "sess-bash-identity";

std::string BashArgs(std::string_view marker) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("command", pike::test::spill::OverflowCommand(marker));
  w.EndObject();
  return w.Finish();
}

std::string SpillScript(std::string_view marker) {
  return "const a=['" + std::string{marker} +
         "']; for(let i=0;i<400;++i)a.push('row-'+i+'-'+'x'.repeat(90)); "
         "return a.join('\\n');";
}

std::optional<std::string> ExtractHookSpillPath(std::string_view preview) {
  const std::size_t at = preview.find(kHookMarkerAnchor);
  if (at == std::string_view::npos) return std::nullopt;
  const std::size_t start = at + kHookMarkerAnchor.size();
  const std::size_t end = preview.find(']', start);
  if (end == std::string_view::npos || end == start) return std::nullopt;
  return std::string{preview.substr(start, end - start)};
}

// Returns 0 when created, 1 when already present, -1 on other failure.
int CreateFileExclusive(const std::string& path, std::string_view content) {
  const int raw = ::open(
      path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (raw < 0) return errno == EEXIST ? 1 : -1;
  UniqueFd fd{raw};
  const bool ok =
      pike::WriteAllFd(fd.Get(), content, "fixture trap file").has_value() &&
      fd.Close() == 0;
  if (!ok) {
    (void)fd.Close();
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return -1;
  }
  return 0;
}

std::vector<std::string> DirEntries(const std::string& dir) {
  std::vector<std::string> out;
  std::error_code ec;
  std::filesystem::directory_iterator it{std::filesystem::path{dir}, ec};
  if (ec) return out;
  for (const std::filesystem::directory_iterator end; it != end;
       it.increment(ec)) {
    if (ec) return {};
    out.push_back(it->path().string());
  }
  return out;
}

ToolOutcome BashOrFail(ToolPipeline& pipe, EventLoop& loop, std::string id,
                       std::string_view marker) {
  const std::vector<ToolCallRequest> calls{
      {.id = std::move(id), .name = "bash", .arguments = BashArgs(marker)}};
  const auto outs = ExecuteBatchSync(loop, pipe, calls);
  REQUIRE(outs.size() == 1U);
  return outs.front();
}

ToolOutcome ReadOrFail(ToolPipeline& pipe, EventLoop& loop,
                       std::string_view path, std::string id,
                       std::optional<std::int64_t> offset = {},
                       std::optional<std::int64_t> limit = {}) {
  const std::vector<ToolCallRequest> calls{
      {.id = std::move(id),
       .name = "read",
       .arguments = MakeReadArgs(path, offset, limit)}};
  const auto outs = ExecuteBatchSync(loop, pipe, calls);
  REQUIRE(outs.size() == 1U);
  return outs.front();
}

bool PlantSymlink(const std::string& target, const std::string& link_path) {
  return ::symlink(target.c_str(), link_path.c_str()) == 0 || errno == EEXIST;
}

void CheckPrivateModes(const std::string& dir,
                       const std::vector<std::string>& files) {
  using pike::test::spill::FileModeOf;
  using pike::test::spill::IsRegularFilePath;
  CHECK(FileModeOf(dir) == 0700);
  for (const std::string& f : files) {
    CAPTURE(f);
    CHECK(IsRegularFilePath(f));
    CHECK(FileModeOf(f) == 0600);
  }
}

ToolPipeline::Config BaseConfig(const std::string& ws, const std::string& art,
                                std::string_view session_id) {
  return {.workspace_root = ws,
          .artifacts_dir = art,
          .bash_session_env = {.session_id = std::string{session_id}}};
}

enum class SpillOp : std::uint8_t {
  kRepeatPlain = 0,
  kRepeatLinkTrap,
  kSlashLinkTrap,
  kUnderFileTrap,
};

std::string DescribeSpillOp(SpillOp op) {
  switch (op) {
    case SpillOp::kRepeatPlain:
      return "spill(id='repeat')";
    case SpillOp::kRepeatLinkTrap:
      return "plant-link(repeat.log)+spill(id='repeat')";
    case SpillOp::kSlashLinkTrap:
      return "plant-link(same_a.log)+spill(id='same/a')";
    case SpillOp::kUnderFileTrap:
      return "plant-file(same_a.log)+spill(id='same_a')";
  }
  return "unknown";
}

// Non-fatal model runner for PropertyTest: returns a violation string instead
// of asserting fatally so shrinking can replay subsets freely.
std::optional<std::string> RunSpillSequence(const std::vector<SpillOp>& ops) {
  TempDir root;
  const std::string ws = root.Path() + "/ws";
  const std::string art = root.Path() + "/art";
  std::error_code ec;
  std::filesystem::create_directories(ws, ec);
  std::filesystem::create_directories(art, ec);
  if (ec) return std::string{"fixture directory creation failed"};

  EventLoop loop;
  ToolPipeline pipe{loop, BaseConfig(ws, art, "prop-sess")};

  const std::string session_dir = art + "/prop-sess";
  std::vector<std::pair<std::string, std::string>> released;
  std::vector<std::pair<std::string, std::string>> victims;
  std::vector<std::string> link_traps;
  std::vector<std::pair<std::string, std::string>> file_traps;

  for (std::size_t step = 0; step < ops.size(); ++step) {
    const SpillOp op = ops[step];
    std::string call_id = "repeat";
    std::string legacy_stem = "repeat";
    if (op == SpillOp::kSlashLinkTrap) {
      call_id = "same/a";
      legacy_stem = "same_a";
    } else if (op == SpillOp::kUnderFileTrap) {
      call_id = "same_a";
      legacy_stem = "same_a";
    }
    const std::string marker =
        "SEQ_MARKER_" + std::to_string(step + 100U) + "_X";
    const std::string victim_path =
        root.Path() + "/victim_" + std::to_string(step) + ".txt";
    const std::string victim_text = "VICTIM_" + std::to_string(step);
    if (!TryWriteFile(victim_path, victim_text)) {
      return std::string{"could not write victim fixture"};
    }
    victims.emplace_back(victim_path, victim_text);

    const std::string trap_path = session_dir + "/" + legacy_stem + ".log";
    if (op == SpillOp::kRepeatLinkTrap || op == SpillOp::kSlashLinkTrap) {
      std::filesystem::create_directories(session_dir, ec);
      if (ec) return std::string{"could not create session trap directory"};
      if (::symlink(victim_path.c_str(), trap_path.c_str()) != 0 &&
          errno != EEXIST) {
        return std::string{"could not plant symlink trap"};
      }
      // EEXIST may come from an earlier regular-file trap; only track links.
      if (pike::test::spill::IsSymlinkPath(trap_path))
        link_traps.push_back(trap_path);
    } else if (op == SpillOp::kUnderFileTrap) {
      std::filesystem::create_directories(session_dir, ec);
      if (ec) return std::string{"could not create session trap directory"};
      const int rc = CreateFileExclusive(trap_path, victim_text);
      if (rc < 0) return std::string{"could not plant regular trap"};
      if (rc == 0) file_traps.emplace_back(trap_path, victim_text);
    }

    const auto outs = ExecuteBatchSync(
        loop, pipe,
        std::vector<ToolCallRequest>{
            {.id = call_id, .name = "bash", .arguments = BashArgs(marker)}},
        std::chrono::seconds{30});
    if (outs.size() != 1U) return std::string{"bash batch did not settle"};
    if (!outs[0].success) return std::string{"spilling bash command failed"};
    if (!outs[0].spilled_output_path.has_value() ||
        outs[0].spilled_output_path->empty()) {
      return std::string{"overflowing bash output produced no spill path"};
    }
    const std::string path = *outs[0].spilled_output_path;
    for (const auto& entry : released) {
      if (entry.first == path) {
        return std::string{"spill path reused, overwriting earlier file: "} +
               path;
      }
    }
    released.emplace_back(path, marker);
  }

  for (const std::string& trap : link_traps) {
    if (!pike::test::spill::IsSymlinkPath(trap)) {
      return std::string{"planted symlink trap was replaced or removed"};
    }
  }
  for (const auto& victim : victims) {
    const auto got = pike::ReadFileToString(victim.first);
    if (!got.has_value() || *got != victim.second) {
      return std::string{"symlink target content changed"};
    }
  }
  for (const auto& trap : file_traps) {
    const auto got = pike::ReadFileToString(trap.first);
    if (!got.has_value() || *got != trap.second) {
      return std::string{"preexisting regular trap content changed"};
    }
  }
  for (std::size_t i = 0; i < released.size(); ++i) {
    const auto rd = ExecuteBatchSync(
        loop, pipe,
        std::vector<ToolCallRequest>{
            {.id = "prop_rd_" + std::to_string(i),
             .name = "read",
             .arguments = MakeReadArgs(released[i].first, 1, 1)}},
        std::chrono::seconds{30});
    if (rd.size() != 1U || !rd[0].success ||
        rd[0].content.find(released[i].second) == std::string::npos) {
      return std::string{"released spill not readable via read: "} +
             released[i].first;
    }
  }
  return std::nullopt;
}

// Ignores SIGXFSZ and sets only RLIMIT_FSIZE's soft limit so partial
// regular-file writes fail with EFBIG; restores both on scope exit. Pipes are
// unaffected.
class ScopedFileSizeLimit {
 public:
  explicit ScopedFileSizeLimit(rlim_t max_bytes) {
    REQUIRE(::getrlimit(RLIMIT_FSIZE, &old_limit_) == 0);
    const struct rlimit lim{max_bytes, old_limit_.rlim_max};
    struct sigaction ign{};
    ign.sa_handler = SIG_IGN;
    ::sigemptyset(&ign.sa_mask);
    REQUIRE(::sigaction(SIGXFSZ, &ign, &old_action_) == 0);
    REQUIRE(::setrlimit(RLIMIT_FSIZE, &lim) == 0);
    active_ = true;
  }
  ScopedFileSizeLimit(const ScopedFileSizeLimit&) = delete;
  ScopedFileSizeLimit& operator=(const ScopedFileSizeLimit&) = delete;
  ~ScopedFileSizeLimit() noexcept {
    if (!active_) return;
    (void)::setrlimit(RLIMIT_FSIZE, &old_limit_);
    (void)::sigaction(SIGXFSZ, &old_action_, nullptr);
  }

 private:
  struct rlimit old_limit_{};
  struct sigaction old_action_{};
  bool active_{false};
};

}  // namespace spill_file_identity_test

TEST_CASE("Output Spill assigns names independently of Tool Call IDs") {
  using namespace spill_file_identity_test;
  SUBCASE("repeated bash call IDs keep both logs") {
    ToolHarness h{{.bash_session_env = {.session_id = "sess-bash-repeat"}},
                  /*with_art=*/true};
    const auto first = h.Bash(BashArgs("FIRST_BASH_MARKER"), "dup");
    const auto second = h.Bash(BashArgs("SECOND_BASH_MARKER"), "dup");
    REQUIRE(first.success);
    REQUIRE(second.success);
    REQUIRE(first.spilled_output_path.has_value());
    REQUIRE(second.spilled_output_path.has_value());
    CHECK(*first.spilled_output_path != *second.spilled_output_path);
    CHECK(std::filesystem::path{*first.spilled_output_path}.filename() !=
          "dup.log");
    CHECK(std::filesystem::path{*second.spilled_output_path}.filename() !=
          "dup.log");

    const auto r1 = h.ReadSpill(*first.spilled_output_path, 1, 400);
    const auto r2 = h.ReadSpill(*second.spilled_output_path, 1, 400);
    CHECK(r1.success);
    CHECK(r2.success);
    CheckContainsAll(r1.content, {"FIRST_BASH_MARKER"});
    CheckContainsNone(r1.content, {"SECOND_BASH_MARKER"});
    CheckContainsAll(r2.content, {"SECOND_BASH_MARKER"});
    CheckContainsNone(r2.content, {"FIRST_BASH_MARKER"});
  }

  SUBCASE("similar call IDs that sanitize alike stay distinct") {
    ToolHarness h{{.bash_session_env = {.session_id = "sess-bash-similar"}},
                  /*with_art=*/true};
    const auto a = h.Bash(BashArgs("SIMILAR_SLASH_MARKER"), "same/a");
    const auto b = h.Bash(BashArgs("SIMILAR_UNDER_MARKER"), "same_a");
    const auto c = h.Bash(BashArgs("SIMILAR_COLON_MARKER"), "same:a");
    REQUIRE(a.spilled_output_path.has_value());
    REQUIRE(b.spilled_output_path.has_value());
    REQUIRE(c.spilled_output_path.has_value());
    CHECK(*a.spilled_output_path != *b.spilled_output_path);
    CHECK(*b.spilled_output_path != *c.spilled_output_path);
    CHECK(*a.spilled_output_path != *c.spilled_output_path);

    const auto ra = h.ReadSpill(*a.spilled_output_path, 1, 2);
    const auto rb = h.ReadSpill(*b.spilled_output_path, 1, 2);
    const auto rc = h.ReadSpill(*c.spilled_output_path, 1, 2);
    CHECK(ra.success);
    CHECK(rb.success);
    CHECK(rc.success);
    CheckContainsAll(ra.content, {"SIMILAR_SLASH_MARKER"});
    CheckContainsAll(rb.content, {"SIMILAR_UNDER_MARKER"});
    CheckContainsAll(rc.content, {"SIMILAR_COLON_MARKER"});
  }

  SUBCASE("codemode script output spills") {
    ToolHarness h{{.bash_session_env = {.session_id = "sess-cm-repeat"}},
                  /*with_art=*/true};
    const auto a =
        h.Code(SpillScript("CM_FIRST_MARKER"), "cm_dup", std::nullopt, 500U);
    const auto b =
        h.Code(SpillScript("CM_SECOND_MARKER"), "cm_dup", std::nullopt, 500U);
    REQUIRE(a.success);
    REQUIRE(b.success);
    REQUIRE(a.spilled_output_path.has_value());
    REQUIRE(b.spilled_output_path.has_value());
    CHECK(*a.spilled_output_path != *b.spilled_output_path);
    CHECK(std::filesystem::path{*a.spilled_output_path}.filename() !=
          "cm_dup.log");

    const auto ra = h.ReadSpill(*a.spilled_output_path, 1, 2);
    const auto rb = h.ReadSpill(*b.spilled_output_path, 1, 2);
    CHECK(ra.success);
    CHECK(rb.success);
    CheckContainsAll(ra.content, {"CM_FIRST_MARKER"});
    CheckContainsAll(rb.content, {"CM_SECOND_MARKER"});
  }

  SUBCASE("grep search output spills") {
    EventLoop loop;
    auto pool = pike::OffloadPool::Create(loop, 2);
    REQUIRE(pool.has_value());
    TempDir ws;
    TempDir art;
    std::string alpha_lines;
    for (int i = 0; i < 80; ++i)
      alpha_lines += "NEEDLE_ALPHA row " + std::to_string(i) +
                     " xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\n";
    std::string beta_lines;
    for (int i = 0; i < 80; ++i)
      beta_lines += "NEEDLE_BETA row " + std::to_string(i) +
                    " yyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyy\n";
    WriteFile(ws.Path() + "/alpha.txt", alpha_lines);
    WriteFile(ws.Path() + "/beta.txt", beta_lines);

    ToolPipeline pipe{loop,
                      {.workspace_root = ws.Path(),
                       .artifacts_dir = art.Path(),
                       .spillover_threshold_bytes = 512U,
                       .bash_session_env = {.session_id = "sess-grep-repeat"},
                       .offload_pool = pool->get()}};
    const auto call_grep = [&](const std::string& file) {
      const std::string args =
          R"({"pattern":"NEEDLE_","path":")" + file + R"(","limit":500})";
      const auto outs = ExecuteBatchSync(
          loop, pipe,
          std::vector<ToolCallRequest>{
              {.id = "grep_dup", .name = "grep", .arguments = args}});
      REQUIRE(outs.size() == 1U);
      return outs.front();
    };
    const auto ga = call_grep("alpha.txt");
    const auto gb = call_grep("beta.txt");
    REQUIRE(ga.success);
    REQUIRE(gb.success);
    REQUIRE(ga.spilled_output_path.has_value());
    REQUIRE(gb.spilled_output_path.has_value());
    CHECK(*ga.spilled_output_path != *gb.spilled_output_path);
    CHECK(std::filesystem::path{*ga.spilled_output_path}.filename() !=
          "grep_dup.log");

    const auto ra =
        ReadOrFail(pipe, loop, *ga.spilled_output_path, "rg_a", 1, 200);
    const auto rb =
        ReadOrFail(pipe, loop, *gb.spilled_output_path, "rg_b", 1, 200);
    CHECK(ra.success);
    CHECK(rb.success);
    CheckContainsAll(ra.content, {"NEEDLE_ALPHA"});
    CheckContainsNone(ra.content, {"NEEDLE_BETA"});
    CheckContainsAll(rb.content, {"NEEDLE_BETA"});
    CheckContainsNone(rb.content, {"NEEDLE_ALPHA"});
  }

  SUBCASE("hook context spills") {
    TempDir dir;
    HookOutputSpillContext ctx{.artifacts_dir = dir.Path() + "/artifacts",
                               .cwd = dir.Path(),
                               .session_id = "sess-hook-repeat"};
    const std::string text1 =
        "HOOK_ONE_HEAD\n" + std::string(8000, 'a') + "\nHOOK_ONE_TAIL";
    const std::string text2 =
        "HOOK_TWO_HEAD\n" + std::string(8000, 'b') + "\nHOOK_TWO_TAIL";
    const auto p1 =
        ExtractHookSpillPath(BudgetHookAdditionalContext(text1, 100, ctx));
    const auto p2 =
        ExtractHookSpillPath(BudgetHookAdditionalContext(text2, 100, ctx));
    REQUIRE(p1.has_value());
    REQUIRE(p2.has_value());
    CHECK(*p1 != *p2);
    CHECK(std::filesystem::path{*p1}.filename().string().starts_with(
        "hook_context-"));
    CHECK(ReadFile(*p1) == text1);
    CHECK(ReadFile(*p2) == text2);
  }
}

TEST_CASE(
    "Output Spill files live in a private session directory with private "
    "modes") {
  using namespace spill_file_identity_test;
  SUBCASE("bash and hook spills use 0700 directory and 0600 files") {
    TempDir root;
    const std::string ws = root.Path() + "/ws";
    const std::string art = root.Path() + "/art";
    std::error_code ec;
    std::filesystem::create_directories(ws, ec);
    REQUIRE_FALSE(ec);

    EventLoop loop;
    ToolPipeline pipe{loop, BaseConfig(ws, art, kBashSessionId)};
    const auto a = BashOrFail(pipe, loop, "m1", "MODE_MARKER_ONE");
    const auto b = BashOrFail(pipe, loop, "m2", "MODE_MARKER_TWO");
    REQUIRE(a.spilled_output_path.has_value());
    REQUIRE(b.spilled_output_path.has_value());

    HookOutputSpillContext ctx{.artifacts_dir = art,
                               .cwd = ws,
                               .session_id = std::string{kBashSessionId}};
    const std::string hook_text =
        "HOOK_MODE_HEAD\n" + std::string(8000, 'h') + "\nHOOK_MODE_TAIL";
    const auto hp =
        ExtractHookSpillPath(BudgetHookAdditionalContext(hook_text, 100, ctx));
    REQUIRE(hp.has_value());

    const std::string expected_dir = art + "/" + std::string{kBashSessionId};
    CHECK(std::filesystem::path{*a.spilled_output_path}.parent_path() ==
          std::filesystem::path{expected_dir});
    CHECK(std::filesystem::path{*b.spilled_output_path}.parent_path() ==
          std::filesystem::path{expected_dir});
    CHECK(std::filesystem::path{*hp}.parent_path() ==
          std::filesystem::path{expected_dir});
    CheckPrivateModes(expected_dir,
                      {*a.spilled_output_path, *b.spilled_output_path, *hp});
  }

  SUBCASE("grep spill uses 0700 directory and 0600 file") {
    EventLoop loop;
    auto pool = pike::OffloadPool::Create(loop, 2);
    REQUIRE(pool.has_value());
    TempDir ws;
    TempDir art;
    std::string lines;
    for (int i = 0; i < 80; ++i)
      lines += "NEEDLE_MODE row " + std::to_string(i) +
               " xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\n";
    WriteFile(ws.Path() + "/alpha.txt", lines);
    ToolPipeline pipe{loop,
                      {.workspace_root = ws.Path(),
                       .artifacts_dir = art.Path(),
                       .spillover_threshold_bytes = 512U,
                       .bash_session_env = {.session_id = "sess-grep-mode"},
                       .offload_pool = pool->get()}};
    const auto outs = ExecuteBatchSync(
        loop, pipe,
        std::vector<ToolCallRequest>{
            {.id = "gm1",
             .name = "grep",
             .arguments = R"({"pattern":"NEEDLE_MODE","path":"alpha.txt"})"}});
    REQUIRE(outs.size() == 1U);
    REQUIRE(outs[0].spilled_output_path.has_value());
    const std::string expected_dir = art.Path() + "/sess-grep-mode";
    CheckPrivateModes(expected_dir, {*outs[0].spilled_output_path});
  }
}

TEST_CASE(
    "Output Spill exclusive creation refuses links and preexisting files") {
  using namespace spill_file_identity_test;
  SUBCASE("bash never touches symlinks or existing files at call-id paths") {
    TempDir root;
    const std::string ws = root.Path() + "/ws";
    const std::string art = root.Path() + "/art";
    const std::string session_dir = art + "/sess-link-guard";
    std::error_code ec;
    std::filesystem::create_directories(ws, ec);
    std::filesystem::create_directories(session_dir, ec);
    REQUIRE_FALSE(ec);

    const std::string sentinel = root.Path() + "/sentinel.txt";
    WriteFile(sentinel, "SENTINEL_CONTENT_INTACT");
    const std::string link_path = session_dir + "/trap_link.log";
    REQUIRE(PlantSymlink(sentinel, link_path));
    const std::string regular_path = session_dir + "/trap_reg.log";
    WriteFile(regular_path, "PREEXISTING_REGULAR_INTACT");
    const std::string sim_link_path = session_dir + "/same_a.log";
    REQUIRE(PlantSymlink(sentinel, sim_link_path));

    EventLoop loop;
    ToolPipeline pipe{loop, BaseConfig(ws, art, "sess-link-guard")};
    const auto a = BashOrFail(pipe, loop, "trap_link", "LINK_GUARD_A");
    const auto b = BashOrFail(pipe, loop, "trap_reg", "LINK_GUARD_B");
    const auto c = BashOrFail(pipe, loop, "same/a", "LINK_GUARD_C");
    const auto d = BashOrFail(pipe, loop, "same_a", "LINK_GUARD_D");

    CHECK(ReadFile(sentinel) == "SENTINEL_CONTENT_INTACT");
    CHECK(pike::test::spill::IsSymlinkPath(link_path));
    CHECK(pike::test::spill::IsSymlinkPath(sim_link_path));
    CHECK(ReadFile(regular_path) == "PREEXISTING_REGULAR_INTACT");

    REQUIRE(a.spilled_output_path.has_value());
    REQUIRE(b.spilled_output_path.has_value());
    REQUIRE(c.spilled_output_path.has_value());
    REQUIRE(d.spilled_output_path.has_value());
    const std::vector<std::string> paths{
        *a.spilled_output_path, *b.spilled_output_path, *c.spilled_output_path,
        *d.spilled_output_path};
    for (const std::string& p : paths) {
      CHECK(p != link_path);
      CHECK(p != regular_path);
      CHECK(p != sim_link_path);
      CHECK(pike::test::spill::IsRegularFilePath(p));
    }
    CheckPrivateModes(session_dir, paths);

    const auto ra = ReadOrFail(pipe, loop, paths[0], "rl_a", 1, 2);
    const auto rb = ReadOrFail(pipe, loop, paths[1], "rl_b", 1, 2);
    const auto rc = ReadOrFail(pipe, loop, paths[2], "rl_c", 1, 2);
    const auto rd = ReadOrFail(pipe, loop, paths[3], "rl_d", 1, 2);
    CHECK(ra.success);
    CHECK(rb.success);
    CHECK(rc.success);
    CHECK(rd.success);
    CheckContainsAll(ra.content, {"LINK_GUARD_A"});
    CheckContainsAll(rb.content, {"LINK_GUARD_B"});
    CheckContainsAll(rc.content, {"LINK_GUARD_C"});
    CheckContainsAll(rd.content, {"LINK_GUARD_D"});
  }

  SUBCASE(
      "session spill directory symlink is refused without changing status") {
    TempDir root;
    const std::string ws = root.Path() + "/ws";
    const std::string art = root.Path() + "/art";
    const std::string victim_dir = root.Path() + "/victim_dir";
    std::error_code ec;
    std::filesystem::create_directories(ws, ec);
    std::filesystem::create_directories(art, ec);
    std::filesystem::create_directories(victim_dir, ec);
    REQUIRE_FALSE(ec);
    const std::string session_link = art + "/sess-dir-link";
    REQUIRE(PlantSymlink(victim_dir, session_link));

    EventLoop loop;
    ToolPipeline pipe{loop, BaseConfig(ws, art, "sess-dir-link")};
    const auto o = BashOrFail(pipe, loop, "dl1", "DIR_LINK_MARKER");
    CHECK(o.success);
    CHECK_FALSE(o.spilled_output_path.has_value());
    REQUIRE(o.structured_json.has_value());
    const auto details = ParseBashDetails(o);
    CHECK(details.exit_code == std::optional<int>{0});
    CHECK(details.execution_stop == "exited");
    REQUIRE(details.spill_error.has_value());
    CHECK(!details.spill_error->empty());
    CHECK(DirEntries(victim_dir).empty());
    CHECK(pike::test::spill::IsSymlinkPath(session_link));
  }
}

TEST_CASE(
    "Output Spill partial write failure unlinks partial file and keeps "
    "status") {
  using namespace spill_file_identity_test;
  TempDir root;
  const std::string ws = root.Path() + "/ws";
  const std::string art = root.Path() + "/art";
  std::error_code ec;
  std::filesystem::create_directories(ws, ec);
  REQUIRE_FALSE(ec);

  EventLoop loop;
  ToolPipeline pipe{loop, BaseConfig(ws, art, "sess-fsize-limit")};
  ToolOutcome o;
  {
    // 8 KiB soft file-size cap: 25 KiB spill write hits EFBIG mid-stream.
    ScopedFileSizeLimit cap{8192};
    o = BashOrFail(pipe, loop, "fsize1", "FSIZE_LIMIT_MARKER");
  }

  CHECK(o.success);
  CHECK_FALSE(o.spilled_output_path.has_value());
  REQUIRE(o.structured_json.has_value());
  const auto details = ParseBashDetails(o);
  CHECK(details.exit_code == std::optional<int>{0});
  CHECK(details.execution_stop == "exited");
  CHECK_FALSE(details.spill_path.has_value());
  REQUIRE(details.spill_error.has_value());
  CHECK(!details.spill_error->empty());
  CHECK(DirEntries(art + "/sess-fsize-limit").empty());
}

TEST_CASE("Released Output Spill files stay readable for their own Session") {
  using namespace spill_file_identity_test;
  SUBCASE("released spills survive pipeline recreation and read back") {
    TempDir root;
    const std::string ws = root.Path() + "/ws";
    const std::string art = root.Path() + "/art";
    std::error_code ec;
    std::filesystem::create_directories(ws, ec);
    REQUIRE_FALSE(ec);

    std::string path_a;
    std::string path_b;
    {
      EventLoop loop;
      ToolPipeline pipe{loop, BaseConfig(ws, art, "sess-reopen")};
      const auto a = BashOrFail(pipe, loop, "r1", "REOPEN_MARKER_A");
      const auto b = BashOrFail(pipe, loop, "r2", "REOPEN_MARKER_B");
      REQUIRE(a.spilled_output_path.has_value());
      REQUIRE(b.spilled_output_path.has_value());
      path_a = *a.spilled_output_path;
      path_b = *b.spilled_output_path;
    }

    EventLoop loop2;
    ToolPipeline pipe2{loop2, BaseConfig(ws, art, "sess-reopen")};
    const auto ra = ReadOrFail(pipe2, loop2, path_a, "rr_a", 1, 400);
    const auto rb = ReadOrFail(pipe2, loop2, path_b, "rr_b", 1, 400);
    CHECK(ra.success);
    CHECK(rb.success);
    CheckContainsAll(ra.content, {"REOPEN_MARKER_A"});
    CheckContainsNone(ra.content, {"REOPEN_MARKER_B"});
    CheckContainsAll(rb.content, {"REOPEN_MARKER_B"});
    CheckContainsNone(rb.content, {"REOPEN_MARKER_A"});

    const auto page = ReadOrFail(pipe2, loop2, path_a, "rr_page", 2, 1);
    CHECK(page.success);
    CheckContainsAll(page.content, {"pad-001"});
    CheckContainsNone(page.content, {"pad-002"});
  }
}

TEST_CASE("Property: Output Spill never replaces or removes released files") {
  using namespace spill_file_identity_test;
  Property<SpillOp> prop{
      .generate = [](Rng& rng) -> SpillOp {
        return static_cast<SpillOp>(rng.Below(4U));
      },
      .run =
          [](const std::vector<SpillOp>& ops) { return RunSpillSequence(ops); },
      .print = [](const SpillOp& op) { return DescribeSpillOp(op); },
  };
  Check(prop, Budget{.runs = 12, .max_ops = 8});
  const std::vector<SpillOp> alphabet{
      SpillOp::kRepeatPlain, SpillOp::kRepeatLinkTrap, SpillOp::kSlashLinkTrap,
      SpillOp::kUnderFileTrap};
  CheckExhaustive(prop, alphabet, Bound{.depth = 3});
}
