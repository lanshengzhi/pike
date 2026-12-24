#!/usr/bin/env bash
# Regenerates checked-in Milestone 1 & Milestone 2 Host Protocol golden session
# transcripts and probe fixtures under tests/fixtures/host_protocol/ directly
# from the real `pike` binary (or caller-supplied PIKE_BIN).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${PIKE_BUILD_DIR:-${REPO_ROOT}/build/dev}"

CMAKE_BUILD_PARALLEL_LEVEL="${CMAKE_BUILD_PARALLEL_LEVEL:-2}" \
  cmake --build "${BUILD_DIR}" --target pike pike_fake_mcp_server pike_fake_mcp_http_server pike_tests
PIKE_UPDATE_GOLDEN=1 "${BUILD_DIR}/pike_tests" --test-case="*Host Protocol Golden*"
echo "Updated Host Protocol and Probe golden fixtures under ${REPO_ROOT}/tests/fixtures/host_protocol/"
git -C "${REPO_ROOT}" diff --stat -- tests/fixtures/host_protocol
echo "These fixtures are protected acceptance files: justify every change in the PR."
