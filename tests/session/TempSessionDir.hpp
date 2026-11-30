#pragma once

#include "TestUtils.hpp"

#include <string>

namespace pike::test {

// RAII temporary directory holding one isolated JSONL session store directory
// per test. `path()` returns a child directory that is not created eagerly so
// lazy creation tests can verify no directory or session file exists before
// the first committed record.
class TempSessionDir {
 public:
  [[nodiscard]] const std::string& dir() const { return root_.Path(); }
  [[nodiscard]] std::string path() const { return dir() + "/sessions"; }

 private:
  TempDir root_{"/tmp/pike-session-test-XXXXXX"};
};

}  // namespace pike::test
