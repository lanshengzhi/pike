#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

namespace pike::test {

// RAII temporary directory holding one isolated JSONL session store directory
// per test. `path()` returns a child directory that is not created eagerly so
// lazy creation tests can verify no directory or session file exists before
// the first committed record.
class TempSessionDir {
 public:
  TempSessionDir() {
    char tmpl[] = "/tmp/pike-session-test-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
      dir_ = made;
    }
  }
  ~TempSessionDir() {
    if (!dir_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(dir_, ec);
    }
  }
  TempSessionDir(const TempSessionDir&) = delete;
  TempSessionDir& operator=(const TempSessionDir&) = delete;

  [[nodiscard]] const std::string& dir() const { return dir_; }
  [[nodiscard]] std::string path() const { return dir_ + "/sessions"; }

 private:
  std::string dir_{};
};

}  // namespace pike::test
