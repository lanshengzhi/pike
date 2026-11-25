#pragma once

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace pike::test {

// RAII temporary directory holding one isolated SQLite session store directory
// per test. `path()` returns a child directory that is not created eagerly so
// lazy creation tests can verify no directory or database file exists before
// the first committed record.
class TempSessionDb {
 public:
  TempSessionDb() {
    char tmpl[] = "/tmp/pike-session-test-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
      dir_ = made;
    }
  }
  ~TempSessionDb() {
    if (!dir_.empty()) {
      const std::string cmd = "rm -rf '" + dir_ + "'";
      if (std::system(cmd.c_str()) != 0) {
        // Best-effort cleanup.
      }
    }
  }
  TempSessionDb(const TempSessionDb&) = delete;
  TempSessionDb& operator=(const TempSessionDb&) = delete;

  [[nodiscard]] const std::string& dir() const { return dir_; }
  [[nodiscard]] std::string path() const { return dir_ + "/sessions"; }

 private:
  std::string dir_{};
};

}  // namespace pike::test
