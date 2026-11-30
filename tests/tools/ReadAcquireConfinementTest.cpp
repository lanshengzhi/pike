#include "ReadAcquire.hpp"
#include "ReadKernel.hpp"
#include "ReadRender.hpp"
#include "pike/support/UniqueFd.hpp"

#include <doctest/doctest.h>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

namespace {

using namespace pike::tools::read_kernel;

std::string MustRenderModelView(const ReadOutcome& outcome,
                                const ReadRequest& req) {
  auto rendered = RenderModelView(outcome, req);
  REQUIRE(rendered.has_value());
  return std::move(*rendered);
}

struct ConfinementTempDir {
  std::string path{};

  ConfinementTempDir() {
    std::array<char, 44> tmpl = {"/tmp/pike-read-confine-test-XXXXXX"};
    if (char* made = ::mkdtemp(tmpl.data()); made != nullptr) {
      path = made;
    }
  }

  ~ConfinementTempDir() noexcept {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  }

  ConfinementTempDir(const ConfinementTempDir&) = delete;
  ConfinementTempDir& operator=(const ConfinementTempDir&) = delete;
  ConfinementTempDir(ConfinementTempDir&&) = delete;
  ConfinementTempDir& operator=(ConfinementTempDir&&) = delete;
};

void WriteTextFile(const std::string& path, std::string_view content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  REQUIRE(out.good());
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  REQUIRE(out.good());
}

}  // namespace

TEST_CASE(
    "ReadAcquire ConfinedToRoot: reads regular files and intra-root symlinks "
    "inside root") {
  ConfinementTempDir root;
  REQUIRE(!root.path.empty());

  const std::string top_file = root.path + "/hello.txt";
  WriteTextFile(top_file, "hello confined\n");

  const std::string subdir = root.path + "/nested";
  REQUIRE(::mkdir(subdir.c_str(), 0755) == 0);
  const std::string nested_file = subdir + "/deep.txt";
  WriteTextFile(nested_file, "deep value\n");

  const std::string sibling_link = root.path + "/link_to_deep.txt";
  REQUIRE(::symlink("nested/deep.txt", sibling_link.c_str()) == 0);

  const std::string up_inside_link = subdir + "/link_to_top.txt";
  REQUIRE(::symlink("../hello.txt", up_inside_link.c_str()) == 0);

  const PathPolicy policy = PathPolicy::ConfinedToRoot(root.path);

  SUBCASE("relative path at root succeeds") {
    const ReadRequest req{.display_path = "hello.txt"};
    const auto res = ReadFromPath("hello.txt", policy, req);
    REQUIRE(res.has_value());
    CHECK(MustRenderModelView(*res, req) ==
          "File: hello.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "hello confined\n");
    CHECK(res->canonical_path.ends_with("/hello.txt"));
    CHECK(res->identity.ino != 0U);
    CHECK(res->identity.size == 15U);
  }

  SUBCASE(
      "nested relative path with internal .. staying inside root succeeds") {
    const ReadRequest req{.display_path = "nested/../hello.txt"};
    const auto res = ReadFromPath("nested/../hello.txt", policy, req);
    REQUIRE(res.has_value());
    CHECK(MustRenderModelView(*res, req) ==
          "File: nested/../hello.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "hello confined\n");
  }

  SUBCASE("absolute path inside root succeeds") {
    const ReadRequest req{.display_path = nested_file};
    const auto res = ReadFromPath(nested_file, policy, req);
    REQUIRE(res.has_value());
    CHECK(MustRenderModelView(*res, req) == "File: " + nested_file +
                                                " (lines 1-1 of 1)\n"
                                                "1\xE2\x86\x92"
                                                "deep value\n");
    CHECK(res->canonical_path.ends_with("/nested/deep.txt"));
  }

  SUBCASE("relative symlink pointing deeper inside root succeeds") {
    const ReadRequest req{.display_path = "link_to_deep.txt"};
    const auto res = ReadFromPath("link_to_deep.txt", policy, req);
    REQUIRE(res.has_value());
    CHECK(MustRenderModelView(*res, req) ==
          "File: link_to_deep.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "deep value\n");
    CHECK(res->canonical_path.ends_with("/nested/deep.txt"));
  }

  SUBCASE("relative symlink using .. that stays inside root succeeds") {
    const ReadRequest req{.display_path = "nested/link_to_top.txt"};
    const auto res = ReadFromPath("nested/link_to_top.txt", policy, req);
    REQUIRE(res.has_value());
    CHECK(MustRenderModelView(*res, req) ==
          "File: nested/link_to_top.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "hello confined\n");
    CHECK(res->canonical_path.ends_with("/hello.txt"));
  }

  SUBCASE("absolute symlink pointing inside root succeeds") {
    const std::string abs_file_link = root.path + "/abs_to_deep.txt";
    REQUIRE(::symlink(nested_file.c_str(), abs_file_link.c_str()) == 0);
    const ReadRequest req{.display_path = "abs_to_deep.txt"};
    const auto res = ReadFromPath("abs_to_deep.txt", policy, req);
    REQUIRE(res.has_value());
    CHECK(MustRenderModelView(*res, req) ==
          "File: abs_to_deep.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "deep value\n");
    CHECK(res->canonical_path.ends_with("/nested/deep.txt"));
  }

  SUBCASE("absolute directory symlink pointing inside root succeeds") {
    const std::string abs_dir_link = root.path + "/abs_nested_dir";
    REQUIRE(::symlink(subdir.c_str(), abs_dir_link.c_str()) == 0);
    const ReadRequest req{.display_path = "abs_nested_dir/deep.txt"};
    const auto res = ReadFromPath("abs_nested_dir/deep.txt", policy, req);
    REQUIRE(res.has_value());
    CHECK(MustRenderModelView(*res, req) ==
          "File: abs_nested_dir/deep.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "deep value\n");
    CHECK(res->canonical_path.ends_with("/nested/deep.txt"));
  }
}

TEST_CASE(
    "ReadAcquire ConfinedToRoot: rejects traversal, external absolute paths, "
    "and escaping symlinks without leaking existence") {
  ConfinementTempDir sandbox;
  REQUIRE(!sandbox.path.empty());

  const std::string root_dir = sandbox.path + "/workspace";
  const std::string sibling_dir = sandbox.path + "/workspace_sibling";
  const std::string outside_dir = sandbox.path + "/outside";
  REQUIRE(::mkdir(root_dir.c_str(), 0755) == 0);
  REQUIRE(::mkdir(sibling_dir.c_str(), 0755) == 0);
  REQUIRE(::mkdir(outside_dir.c_str(), 0755) == 0);

  const std::string inside_file = root_dir + "/inside.txt";
  WriteTextFile(inside_file, "safe\n");
  const std::string nested_dir = root_dir + "/sub";
  REQUIRE(::mkdir(nested_dir.c_str(), 0755) == 0);

  const std::string outside_secret = outside_dir + "/secret.txt";
  const std::string outside_missing = outside_dir + "/does_not_exist.txt";
  WriteTextFile(outside_secret, "top secret\n");

  const std::string sibling_secret = sibling_dir + "/secret.txt";
  WriteTextFile(sibling_secret, "sibling secret\n");

  const PathPolicy policy = PathPolicy::ConfinedToRoot(root_dir);

  auto expect_policy_violation = [&](std::string_view target) -> std::string {
    const auto res = AcquireTarget(target, policy);
    REQUIRE(!res.has_value());
    const auto* violation = std::get_if<PathPolicyViolation>(&res.error());
    REQUIRE(violation != nullptr);
    if (violation == nullptr) {
      return {};
    }
    const pike::Error rendered = RenderReadError(res.error(), target);
    CHECK(rendered.code == pike::ErrorCode::kPermissionDenied);
    return violation->detail;
  };

  SUBCASE("relative .. traversal escapes do not leak external existence") {
    const std::string existing_detail =
        expect_policy_violation("../outside/secret.txt");
    const std::string missing_detail =
        expect_policy_violation("../outside/does_not_exist.txt");
    CHECK(existing_detail == missing_detail);

    (void)expect_policy_violation("..");
    (void)expect_policy_violation("sub/../../outside/secret.txt");
    // Escaping above root then re-entering root is still blocked by
    // RESOLVE_BENEATH.
    (void)expect_policy_violation("sub/../../workspace/inside.txt");
  }

  SUBCASE("external absolute paths and prefix attacks do not leak existence") {
    const std::string existing_detail = expect_policy_violation(outside_secret);
    const std::string missing_detail = expect_policy_violation(outside_missing);
    CHECK(existing_detail == missing_detail);

    // Sibling directory sharing root_dir as a string prefix must be rejected.
    (void)expect_policy_violation(sibling_secret);

    // Absolute paths rooted under root_dir that escape via .. must be rejected.
    (void)expect_policy_violation(root_dir + "/../outside/secret.txt");
    (void)expect_policy_violation(root_dir + "/sub/../../outside/secret.txt");

    // Absolute path starting outside root and traversing back in is rejected.
    (void)expect_policy_violation(outside_dir + "/../workspace/inside.txt");
  }

  SUBCASE("symlinks targeting outside root fail without leaking existence") {
    REQUIRE(::symlink("../outside/secret.txt",
                      (root_dir + "/rel_escape_existing").c_str()) == 0);
    REQUIRE(::symlink("../outside/does_not_exist.txt",
                      (root_dir + "/rel_escape_missing").c_str()) == 0);
    REQUIRE(::symlink(outside_secret.c_str(),
                      (root_dir + "/abs_escape_existing").c_str()) == 0);
    REQUIRE(::symlink(outside_missing.c_str(),
                      (root_dir + "/abs_escape_missing").c_str()) == 0);
    REQUIRE(::symlink(outside_dir.c_str(),
                      (root_dir + "/dir_escape_link").c_str()) == 0);
    REQUIRE(::symlink("hop2_escape", (root_dir + "/hop1_escape").c_str()) == 0);
    REQUIRE(::symlink("../outside/secret.txt",
                      (root_dir + "/hop2_escape").c_str()) == 0);
    REQUIRE(::symlink((root_dir + "/../outside/secret.txt").c_str(),
                      (root_dir + "/abs_dotdot_escape").c_str()) == 0);

    const std::string rel_exist =
        expect_policy_violation("rel_escape_existing");
    const std::string rel_miss = expect_policy_violation("rel_escape_missing");
    CHECK(rel_exist == rel_miss);

    const std::string abs_exist =
        expect_policy_violation("abs_escape_existing");
    const std::string abs_miss = expect_policy_violation("abs_escape_missing");
    CHECK(abs_exist == abs_miss);

    const std::string dir_exist =
        expect_policy_violation("dir_escape_link/secret.txt");
    const std::string dir_miss =
        expect_policy_violation("dir_escape_link/does_not_exist.txt");
    CHECK(dir_exist == dir_miss);

    // Escaping directory symlink itself is also blocked.
    (void)expect_policy_violation("dir_escape_link");

    (void)expect_policy_violation("hop1_escape");
    (void)expect_policy_violation(root_dir + "/rel_escape_existing");
    (void)expect_policy_violation("abs_dotdot_escape");
  }
}

TEST_CASE(
    "ReadAcquire ConfinedToRoot: supports in-root directories and rejects "
    "FIFO and socket non-blockingly with UnsupportedFileKind") {
  ConfinementTempDir root;
  REQUIRE(!root.path.empty());
  const PathPolicy policy = PathPolicy::ConfinedToRoot(root.path);

  SUBCASE("FIFO without writer fails non-blockingly with kFifo") {
    const std::string fifo = root.path + "/unopened.fifo";
    REQUIRE(::mkfifo(fifo.c_str(), 0644) == 0);

    const auto started = std::chrono::steady_clock::now();
    const auto res = ReadFromPath("unopened.fifo", policy,
                                  ReadRequest{.display_path = "unopened.fifo"});
    const auto elapsed = std::chrono::steady_clock::now() - started;

    REQUIRE(!res.has_value());
    const auto* err = std::get_if<UnsupportedFileKind>(&res.error());
    REQUIRE(err != nullptr);
    if (err != nullptr) {
      CHECK(err->kind == FileKind::kFifo);
    }
    CHECK(elapsed < std::chrono::seconds{2});
  }

  SUBCASE("FIFO with live writer and symlink to FIFO fail with kFifo") {
    const std::string fifo = root.path + "/live.fifo";
    REQUIRE(::mkfifo(fifo.c_str(), 0644) == 0);
    const std::string fifo_link = root.path + "/fifo_link";
    REQUIRE(::symlink("live.fifo", fifo_link.c_str()) == 0);

    pike::UniqueFd reader{
        ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)};
    REQUIRE(static_cast<bool>(reader));
    pike::UniqueFd writer{
        ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC)};
    REQUIRE(static_cast<bool>(writer));

    for (std::string_view target :
         {std::string_view{"live.fifo"}, std::string_view{"fifo_link"},
          std::string_view{fifo}}) {
      const auto started = std::chrono::steady_clock::now();
      const auto res = ReadFromPath(
          target, policy, ReadRequest{.display_path = std::string{target}});
      const auto elapsed = std::chrono::steady_clock::now() - started;

      REQUIRE(!res.has_value());
      const auto* err = std::get_if<UnsupportedFileKind>(&res.error());
      REQUIRE(err != nullptr);
      if (err != nullptr) {
        CHECK(err->kind == FileKind::kFifo);
      }
      CHECK(elapsed < std::chrono::seconds{2});
    }
  }

  SUBCASE(
      "in-root directory, root dot, root absolute path, and dir symlink "
      "list cleanly") {
    const std::string subdir = root.path + "/subdir";
    REQUIRE(::mkdir(subdir.c_str(), 0755) == 0);
    WriteTextFile(subdir + "/child.txt", "ok\n");
    REQUIRE(::symlink("subdir", (root.path + "/dir_link").c_str()) == 0);

    for (std::string_view target :
         {std::string_view{"subdir"}, std::string_view{"."},
          std::string_view{root.path}, std::string_view{"dir_link"}}) {
      const auto res = ReadFromPath(
          target, policy, ReadRequest{.display_path = std::string{target}});
      REQUIRE(res.has_value());
      CHECK(res->file_kind == FileKind::kDirectory);
      CHECK(std::holds_alternative<DirectoryProjection>(res->content));
    }
  }

  SUBCASE("unix domain socket inside root fails with kSocket") {
    const std::string sock_path = root.path + "/ipc.sock";
    pike::UniqueFd sock{::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    REQUIRE(static_cast<bool>(sock));
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    REQUIRE(sock_path.size() < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1U);
    REQUIRE(::bind(sock.Get(), reinterpret_cast<const sockaddr*>(&addr),
                   sizeof(addr)) == 0);

    const auto res = ReadFromPath("ipc.sock", policy,
                                  ReadRequest{.display_path = "ipc.sock"});
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<UnsupportedFileKind>(&res.error());
    REQUIRE(err != nullptr);
    if (err != nullptr) {
      CHECK(err->kind == FileKind::kSocket);
    }
  }
}

TEST_CASE(
    "ReadAcquire ConfinedToRoot: root edge cases and Unrestricted default "
    "preservation") {
  ConfinementTempDir sandbox;
  REQUIRE(!sandbox.path.empty());

  const std::string root_dir = sandbox.path + "/root";
  const std::string outside_dir = sandbox.path + "/outside";
  REQUIRE(::mkdir(root_dir.c_str(), 0755) == 0);
  REQUIRE(::mkdir(outside_dir.c_str(), 0755) == 0);

  const std::string inside_file = root_dir + "/note.txt";
  WriteTextFile(inside_file, "inside\n");
  const std::string outside_file = outside_dir + "/ext.txt";
  WriteTextFile(outside_file, "external\n");
  const std::string ext_link = root_dir + "/ext_link.txt";
  REQUIRE(::symlink(outside_file.c_str(), ext_link.c_str()) == 0);

  SUBCASE(
      "missing file inside root returns NotFound with in-root suggestions "
      "only") {
    const PathPolicy policy = PathPolicy::ConfinedToRoot(root_dir);
    const auto rel_res = AcquireTarget("no_such_file.txt", policy);
    REQUIRE(!rel_res.has_value());
    CHECK(std::holds_alternative<NotFound>(rel_res.error()));

    const auto abs_res = AcquireTarget(root_dir + "/no_such_file.txt", policy);
    REQUIRE(!abs_res.has_value());
    CHECK(std::holds_alternative<NotFound>(abs_res.error()));

    // Missing file with typo inside root suggests in-root sibling `note.txt`
    // and never leaks outside directory entries.
    const auto typo_res = ReadFromPath(
        "notes.txt", policy, ReadRequest{.display_path = "notes.txt"});
    REQUIRE(!typo_res.has_value());
    const pike::Error err = RenderReadError(typo_res.error(), "notes.txt");
    CHECK(err.code == pike::ErrorCode::kNotFound);
    CHECK(err.message.find("note.txt") != std::string::npos);
    CHECK(err.message.find("ext.txt") == std::string::npos);
  }

  SUBCASE("trailing slash and symlinked root_dir still confine properly") {
    const std::string root_link = sandbox.path + "/root_link";
    REQUIRE(::symlink(root_dir.c_str(), root_link.c_str()) == 0);

    const PathPolicy trailing_policy =
        PathPolicy::ConfinedToRoot(root_dir + "/");
    const auto ok_trailing =
        ReadFromPath(root_dir + "//note.txt", trailing_policy,
                     ReadRequest{.display_path = "note.txt"});
    REQUIRE(ok_trailing.has_value());
    if (ok_trailing.has_value()) {
      CHECK(ok_trailing->canonical_path.ends_with("/root/note.txt"));
    }

    const PathPolicy symlink_root_policy =
        PathPolicy::ConfinedToRoot(root_link);
    const auto ok_via_link =
        ReadFromPath(root_link + "/note.txt", symlink_root_policy,
                     ReadRequest{.display_path = "note.txt"});
    REQUIRE(ok_via_link.has_value());
    if (ok_via_link.has_value()) {
      CHECK(ok_via_link->canonical_path.ends_with("/root/note.txt"));
    }

    const auto blocked_escape =
        AcquireTarget(root_link + "/../outside/ext.txt", symlink_root_policy);
    REQUIRE(!blocked_escape.has_value());
    CHECK(std::holds_alternative<PathPolicyViolation>(blocked_escape.error()));
  }

  SUBCASE("invalid or missing root_dir fails cleanly") {
    const auto empty_root =
        AcquireTarget("note.txt", PathPolicy::ConfinedToRoot(""));
    REQUIRE(!empty_root.has_value());
    CHECK(std::holds_alternative<InvalidArgument>(empty_root.error()));

    const auto file_root =
        AcquireTarget("note.txt", PathPolicy::ConfinedToRoot(inside_file));
    REQUIRE(!file_root.has_value());
    CHECK(std::holds_alternative<InvalidArgument>(file_root.error()));

    const auto missing_root = AcquireTarget(
        "note.txt", PathPolicy::ConfinedToRoot(sandbox.path + "/missing"));
    REQUIRE(!missing_root.has_value());
    CHECK(std::holds_alternative<NotFound>(missing_root.error()));

    const std::string embedded_nul = std::string{"a"} + '\0' + "b";
    const auto nul_path =
        AcquireTarget(embedded_nul, PathPolicy::ConfinedToRoot(root_dir));
    REQUIRE(!nul_path.has_value());
    CHECK(std::holds_alternative<InvalidArgument>(nul_path.error()));
  }

  SUBCASE(
      "Unrestricted policy still reads external files and external symlinks") {
    const PathPolicy unrestricted = PathPolicy::Unrestricted();
    CHECK(unrestricted.kind == PathPolicyKind::kUnrestricted);

    const ReadRequest ext_req{.display_path = outside_file};
    const auto ext_res = ReadFromPath(outside_file, unrestricted, ext_req);
    REQUIRE(ext_res.has_value());
    if (ext_res.has_value()) {
      CHECK(MustRenderModelView(*ext_res, ext_req) == "File: " + outside_file +
                                                          " (lines 1-1 of 1)\n"
                                                          "1\xE2\x86\x92"
                                                          "external\n");
    }

    const ReadRequest link_req{.display_path = ext_link};
    const auto link_res = ReadFromPath(ext_link, unrestricted, link_req);
    REQUIRE(link_res.has_value());
    if (link_res.has_value()) {
      CHECK(MustRenderModelView(*link_res, link_req) ==
            "File: " + ext_link +
                " (lines 1-1 of 1)\n"
                "1\xE2\x86\x92"
                "external\n");
      CHECK(link_res->canonical_path.ends_with("/outside/ext.txt"));
    }

    // Same external symlink is rejected under ConfinedToRoot.
    const auto confined_link =
        AcquireTarget(ext_link, PathPolicy::ConfinedToRoot(root_dir));
    REQUIRE(!confined_link.has_value());
    CHECK(std::holds_alternative<PathPolicyViolation>(confined_link.error()));
  }

  SUBCASE(
      "ConfinedToRoot directory listing does not follow escaping symlinks "
      "outside root") {
    const std::string ext_dir_link = root_dir + "/ext_dir_link";
    REQUIRE(::symlink(outside_dir.c_str(), ext_dir_link.c_str()) == 0);
    const std::string in_dir = root_dir + "/in_dir";
    REQUIRE(::mkdir(in_dir.c_str(), 0755) == 0);
    const std::string in_dir_link = root_dir + "/in_dir_link";
    REQUIRE(::symlink("in_dir", in_dir_link.c_str()) == 0);

    const PathPolicy confined = PathPolicy::ConfinedToRoot(root_dir);
    const ReadRequest req{.display_path = "."};
    const auto res = ReadFromPath(root_dir, confined, req);
    REQUIRE(res.has_value());
    const auto* dir = std::get_if<DirectoryProjection>(&res->content);
    REQUIRE(dir != nullptr);

    const auto has_entry = [&](std::string_view name) {
      return std::ranges::find(dir->entries, name) != dir->entries.end();
    };
    // Real subdirectories get '/' suffix; symlinks are not followed under
    // ConfinedToRoot so neither external nor internal links leak target type.
    CHECK(has_entry("in_dir/"));
    CHECK(has_entry("in_dir_link"));
    CHECK_FALSE(has_entry("in_dir_link/"));
    CHECK(has_entry("ext_dir_link"));
    CHECK_FALSE(has_entry("ext_dir_link/"));
  }
}

TEST_CASE(
    "ReadAcquire ConfinedToRoot extra_read_roots: authorizes active spill "
    "subdir while enforcing RESOLVE_BENEATH isolation") {
  ConfinementTempDir sandbox;
  REQUIRE(!sandbox.path.empty());

  const std::string workspace = sandbox.path + "/workspace";
  const std::string artifacts = sandbox.path + "/artifacts";
  const std::string sess_a = artifacts + "/sess-a";
  const std::string sess_a2 = artifacts + "/sess-a2";
  const std::string sess_b = artifacts + "/sess-b";
  REQUIRE(::mkdir(workspace.c_str(), 0755) == 0);
  REQUIRE(::mkdir(artifacts.c_str(), 0755) == 0);
  REQUIRE(::mkdir(sess_a.c_str(), 0755) == 0);
  REQUIRE(::mkdir(sess_a2.c_str(), 0755) == 0);
  REQUIRE(::mkdir(sess_b.c_str(), 0755) == 0);

  const std::string ws_file = workspace + "/app.txt";
  const std::string spill_file = sess_a + "/call_1.log";
  const std::string prefix_sibling = sess_a2 + "/other.log";
  const std::string sibling_file = sess_b + "/secret.log";
  WriteTextFile(ws_file, "workspace data\n");
  WriteTextFile(spill_file, "spill line 1\nspill line 2\n");
  WriteTextFile(prefix_sibling, "prefix-colliding secret\n");
  WriteTextFile(sibling_file, "sibling session secret\n");

  const std::string in_spill_link = sess_a + "/alias.log";
  REQUIRE(::symlink("call_1.log", in_spill_link.c_str()) == 0);

  const std::string escape_to_sibling = sess_a + "/escape_sibling.log";
  REQUIRE(::symlink("../sess-b/secret.log", escape_to_sibling.c_str()) == 0);

  const std::string abs_escape = sess_a + "/escape_abs.log";
  REQUIRE(::symlink(sibling_file.c_str(), abs_escape.c_str()) == 0);

  const PathPolicy policy = PathPolicy::ConfinedToRoot(
      workspace, {sess_a, artifacts + "/not-created-yet"});

  SUBCASE("reads workspace files and active session spill files cleanly") {
    const auto ws_res =
        ReadFromPath(ws_file, policy, ReadRequest{.display_path = ws_file});
    REQUIRE(ws_res.has_value());
    CHECK(MustRenderModelView(*ws_res, ReadRequest{.display_path = ws_file})
              .find("workspace data") != std::string::npos);

    const auto spill_res = ReadFromPath(
        spill_file, policy,
        ReadRequest{.display_path = spill_file, .offset = 2, .limit = 1});
    REQUIRE(spill_res.has_value());
    CHECK(MustRenderModelView(
              *spill_res,
              ReadRequest{.display_path = spill_file, .offset = 2, .limit = 1})
              .find("2\xE2\x86\x92"
                    "spill line 2\n") != std::string::npos);

    const auto alias_res = ReadFromPath(
        in_spill_link, policy, ReadRequest{.display_path = in_spill_link});
    REQUIRE(alias_res.has_value());
  }

  SUBCASE(
      "rejects sibling sessions, prefix-colliding dirs, dotdot traversal, and "
      "symlink escapes with PathPolicyViolation") {
    for (const std::string& bad : std::vector<std::string>{
             sibling_file,
             prefix_sibling,
             sess_a + "/../sess-b/secret.log",
             escape_to_sibling,
             abs_escape,
             artifacts + "/not-created-yet/missing.log",
         }) {
      const auto res = AcquireTarget(bad, policy);
      REQUIRE(!res.has_value());
      CHECK(std::holds_alternative<PathPolicyViolation>(res.error()));
    }
  }
}
