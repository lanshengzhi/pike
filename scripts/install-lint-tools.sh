#!/usr/bin/env bash
# Install the pinned clang-format / clang-tidy from scripts/lint-requirements.txt
# into a private venv. scripts/check_format.py and scripts/check_tidy.py prefer
# these binaries over anything on PATH, so local runs match CI byte for byte.
set -euo pipefail

REPO_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
TOOLS_DIR="${PIKE_TOOLS_DIR:-${XDG_CACHE_HOME:-${HOME}/.cache}/pike-tools}"

python3 -m venv "${TOOLS_DIR}"
"${TOOLS_DIR}/bin/pip" install -q -r "${REPO_ROOT}/scripts/lint-requirements.txt"
printf 'Installed lint tools in %s:\n' "${TOOLS_DIR}"
"${TOOLS_DIR}/bin/clang-format" --version
"${TOOLS_DIR}/bin/clang-tidy" --version | grep -m1 'LLVM version'
