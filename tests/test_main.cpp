#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "pike/tools/CodemodeWorker.hpp"

int main(int argc, char** argv) {
  if (pike::tools::IsCodemodeWorkerInvocation(argc, argv)) {
    return pike::tools::RunCodemodeWorkerProcess();
  }
  doctest::Context context;
  context.applyCommandLine(argc, argv);
  return context.run();
}
