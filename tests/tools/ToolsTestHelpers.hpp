#pragma once

#include "TestDsl.hpp"
#include "pike/tools/ToolPipeline.hpp"

namespace pike::test {

inline void CheckFail(const tools::ToolOutcome& o, ErrorCode code) {
  CHECK_FALSE(o.success);
  CHECK(o.error.code == code);
}

}  // namespace pike::test
