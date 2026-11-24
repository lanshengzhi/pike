#include <doctest/doctest.h>

#include "pike/code_intel/LspDiagnosticsBridge.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Task.hpp"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

struct LspTempDir {
  fs::path path{};
  LspTempDir() {
    std::error_code ec;
    path = fs::temp_directory_path(ec) /
           ("pike_lsp_test_" +
            std::to_string(pike::EventLoop::Now().time_since_epoch().count()));
    (void)fs::create_directories(path, ec);
  }
  ~LspTempDir() {
    std::error_code ec;
    (void)fs::remove_all(path, ec);
  }
  LspTempDir(const LspTempDir&) = delete;
  LspTempDir& operator=(const LspTempDir&) = delete;
  LspTempDir(LspTempDir&&) = delete;
  LspTempDir& operator=(LspTempDir&&) = delete;
};

template <typename T>
T RunLspTaskSync(pike::EventLoop& loop, pike::Task<T> task) {
  std::optional<T> holder{};
  auto wrapper = [](pike::Task<T> inner,
                    std::optional<T>& out) -> pike::Task<void> {
    out = co_await std::move(inner);
  };
  pike::AsyncOp op = pike::StartTask(loop, wrapper(std::move(task), holder));
  REQUIRE(loop.RunUntil(op.op, loop.Now() + pike::EventLoop::Milliseconds{5000})
              .has_value());
  REQUIRE(holder.has_value());
  return std::move(*holder);
}

}  // namespace

TEST_CASE(
    "LspDiagnosticsBridge: Content-Length stdio round-trip and "
    "publishDiagnostics") {
  LspTempDir tmp;
  const fs::path script = tmp.path / "fake_lsp.py";
  {
    std::ofstream out{script, std::ios::binary | std::ios::trunc};
    out << R"(import json, sys

def send(msg):
    raw = json.dumps(msg).encode("utf-8")
    sys.stdout.buffer.write(f"Content-Length: {len(raw)}\r\n\r\n".encode("ascii") + raw)
    sys.stdout.buffer.flush()

while True:
    headers = b""
    while not headers.endswith(b"\r\n\r\n"):
        ch = sys.stdin.buffer.read(1)
        if not ch:
            sys.exit(0)
        headers += ch
    length = 0
    for line in headers.decode("ascii").split("\r\n"):
        if line.lower().startswith("content-length:"):
            length = int(line.split(":", 1)[1].strip())
    body = sys.stdin.buffer.read(length)
    msg = json.loads(body.decode("utf-8"))
    method = msg.get("method", "")
    if method == "initialize":
        send({"jsonrpc": "2.0", "id": msg["id"], "result": {"capabilities": {"textDocumentSync": 1}}})
    elif method in ("textDocument/didOpen", "textDocument/didChange"):
        td = msg["params"]["textDocument"]
        uri = td["uri"]
        text = td.get("text") or msg["params"]["contentChanges"][0]["text"]
        diags = []
        if "BROKEN_TOKEN" in text:
            diags.append({
                "range": {"start": {"line": 1, "character": 4}, "end": {"line": 1, "character": 16}},
                "severity": 1,
                "code": "E001",
                "source": "fake-lsp",
                "message": "undeclared identifier BROKEN_TOKEN"
            })
        send({"jsonrpc": "2.0", "method": "textDocument/publishDiagnostics", "params": {"uri": uri, "diagnostics": diags}})
)";
  }

  pike::EventLoop loop;
  pike::ProcDriver driver{loop};

  pike::code_intel::LspDiagnosticsBridge bridge{
      loop, driver,
      pike::code_intel::LspServerConfig{
          .argv = {"python3", "-u", script.string()},
          .workspace_root = tmp.path.string(),
      }};

  const std::string target_cpp = (tmp.path / "bad.cpp").string();
  auto first = RunLspTaskSync(
      loop, bridge.NotifyFileChanged(target_cpp,
                                     "int main() {\n    BROKEN_TOKEN;\n}\n",
                                     pike::EventLoop::Milliseconds{2000}));
  REQUIRE(first.has_value());
  REQUIRE(first->size() == 1);
  CHECK((*first)[0].line == 2);
  CHECK((*first)[0].character == 5);
  CHECK((*first)[0].severity ==
        pike::code_intel::LspDiagnosticSeverity::kError);
  CHECK((*first)[0].code == "E001");
  const std::string summary =
      pike::code_intel::LspDiagnosticsBridge::FormatDiagnosticsSummary(
          "bad.cpp", *first);
  CHECK(summary.find("ERROR 2:5 - undeclared identifier BROKEN_TOKEN [E001]") !=
        std::string::npos);

  auto fixed = RunLspTaskSync(
      loop,
      bridge.NotifyFileChanged(target_cpp, "int main() {\n    return 0;\n}\n",
                               pike::EventLoop::Milliseconds{2000}));
  REQUIRE(fixed.has_value());
  CHECK(fixed->empty());

  bridge.Stop();
}
