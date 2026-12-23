#!/usr/bin/env bash
# Install Pike's fast local pre-commit hook (architecture rules + changed C++ format).
set -euo pipefail

REPO_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
GIT_DIR="$(git -C "${REPO_ROOT}" rev-parse --git-dir)"
if [[ "${GIT_DIR}" != /* ]]; then
  GIT_DIR="${REPO_ROOT}/${GIT_DIR}"
fi

HOOK_PATH="${GIT_DIR}/hooks/pre-commit"
mkdir -p "$(dirname -- "${HOOK_PATH}")"

cat >"${HOOK_PATH}" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(git rev-parse --show-toplevel)"
cd "${REPO_ROOT}"

python3 scripts/check_architecture_rules.py
python3 scripts/check_format.py --changed
EOF

chmod +x "${HOOK_PATH}"
printf 'Installed pre-commit hook at %s\n' "${HOOK_PATH}"
