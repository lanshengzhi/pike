"""Shared, side-effect-free CLI defaults for the performance harnesses."""

from __future__ import annotations

import argparse
import os
import shutil
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]


def default_pike_bin() -> str:
    return os.environ.get("PIKE_BIN", str(REPO_ROOT / "build" / "release" / "pike"))


def default_pi_bin() -> str:
    return os.environ.get("PI_BIN") or shutil.which("pi") or "pi"


def add_common_args(parser: argparse.ArgumentParser, suite: str, *, work_repo: bool = False) -> None:
    parser.add_argument("--pike-bin", default=default_pike_bin(), help="Pike release binary (or PIKE_BIN)")
    parser.add_argument("--pi-bin", default=default_pi_bin(), help="Pi executable (or PI_BIN)")
    parser.add_argument(
        "--output-dir",
        default=os.environ.get("PIKE_BENCH_OUTPUT_DIR", str(REPO_ROOT / "build" / "bench" / suite)),
        help="Result directory (or PIKE_BENCH_OUTPUT_DIR)",
    )
    parser.add_argument(
        "--tmp-root",
        help="Isolated temporary directory; default is a fresh /tmp/pike-bench-* directory",
    )
    if work_repo:
        parser.add_argument(
            "--work-repo",
            default=os.environ.get("PIKE_BENCH_WORK_REPO", str(REPO_ROOT)),
            help="Repository used by agent scenarios (or PIKE_BENCH_WORK_REPO)",
        )


def temporary_root(value: str | None, prefix: str) -> Path:
    """Return a disposable directory, rejecting deletion targets outside /tmp."""
    tmp = Path("/tmp")
    if value is None:
        return Path(tempfile.mkdtemp(prefix=prefix, dir=tmp))
    root = Path(value).expanduser().resolve()
    if root == tmp or tmp not in root.parents:
        raise ValueError("--tmp-root must be a child of /tmp")
    return root


def isolate_home(tmp_root: Path) -> None:
    """Ensure every child resolves user state below the disposable tmp root."""
    home = tmp_root / "home"
    home.mkdir(parents=True, exist_ok=True)
    os.environ["HOME"] = str(home)
    os.environ["XDG_CONFIG_HOME"] = str(home / ".config")
    os.environ["XDG_CACHE_HOME"] = str(home / ".cache")
    os.environ["XDG_DATA_HOME"] = str(home / ".local" / "share")


def apply_common_args(module, args: argparse.Namespace, *, work_repo: bool = False) -> None:
    """Populate the adapted harness' legacy globals after argument parsing."""
    module.PIKE_BIN = str(Path(args.pike_bin).expanduser().resolve())
    module.PI_BIN = str(Path(args.pi_bin).expanduser().resolve()) if os.path.sep in args.pi_bin else args.pi_bin
    module.PIKE_REPO = str(REPO_ROOT)
    module.OUT_DIR = Path(args.output_dir).expanduser().resolve()
    if hasattr(module, "OUT_ROOT"):
        module.OUT_ROOT = module.OUT_DIR
    if work_repo:
        module.OPENCODE_REPO = str(Path(args.work_repo).expanduser().resolve())
