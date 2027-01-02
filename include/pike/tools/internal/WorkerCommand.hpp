#pragma once

#include <string>
#include <vector>

namespace pike::tools {

class ToolPipeline;

// Replace the Worker process for protocol tests on this pipeline only.
void SetWorkerCommandForTests(ToolPipeline& pipeline,
                              std::vector<std::string> argv);

}  // namespace pike::tools
