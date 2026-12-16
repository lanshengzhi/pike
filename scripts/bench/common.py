"""Shared, side-effect-free CLI defaults for the performance harnesses."""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import Any

try:
    from .pike_protocol import infer_default_protocol
except ImportError:  # Direct script execution
    from pike_protocol import infer_default_protocol  # type: ignore[no-redef]

REPO_ROOT = Path(__file__).resolve().parents[2]
PI_FLAVORS = ("auto", "node", "bun")

__all__ = [
    "PI_FLAVORS",
    "REPO_ROOT",
    "add_common_args",
    "apply_common_args",
    "default_pi_bin",
    "default_pi_repo",
    "default_pike_bin",
    "detect_pi_flavor",
    "infer_default_protocol",
    "isolate_home",
    "resolve_pi_target",
    "temporary_root",
]


def default_pike_bin() -> str:
    return os.environ.get("PIKE_BIN", str(REPO_ROOT / "build" / "release" / "pike"))


def default_pi_bin() -> str:
    return os.environ.get("PI_BIN") or shutil.which("pi") or "pi"


def default_pi_repo() -> str | None:
    val = os.environ.get("PI_REPO")
    return val if val else None


def detect_pi_flavor(pi_bin_path: str) -> str:
    """Classify a Pi executable as bun-binary (ELF), node-bundle (JS/shebang), or unknown."""
    resolved = shutil.which(pi_bin_path) if os.path.sep not in pi_bin_path else pi_bin_path
    if not resolved:
        return "unknown"
    p = Path(resolved).expanduser()
    try:
        real = p.resolve(strict=True)
        head = real.read_bytes()[:64]
    except OSError:
        return "unknown"
    if head.startswith(b"\x7fELF"):
        return "bun-binary"
    if head.startswith(b"#!") and (b"node" in head or b"bun" in head) or real.suffix in (".js", ".mjs", ".cjs"):
        return "node-bundle"
    return "unknown"


def resolve_pi_target(
    pi_bin: str,
    *,
    pi_repo: str | None = None,
    pi_flavor: str = "auto",
) -> tuple[str, dict[str, Any]]:
    """Resolve the Pi executable and metadata from either --pi-repo or --pi-bin."""
    if pi_flavor not in PI_FLAVORS:
        raise ValueError(f"Unsupported --pi-flavor: {pi_flavor!r} (expected one of {PI_FLAVORS})")

    if pi_repo:
        repo_path = Path(pi_repo).expanduser().resolve()
        pkg_dir = repo_path / "packages" / "coding-agent"
        bun_candidate = pkg_dir / "dist" / "pi"
        node_candidate = pkg_dir / "dist" / "bundle" / "cli.js"
        fallback_cli = pkg_dir / "dist" / "cli.js"

        chosen: Path | None = None
        if pi_flavor == "bun":
            if bun_candidate.is_file():
                chosen = bun_candidate
            else:
                raise FileNotFoundError(
                    f"Pi Bun binary not found at {bun_candidate}. "
                    f"Build it with: npm --prefix {pkg_dir} run build:binary"
                )
        elif pi_flavor == "node":
            if node_candidate.is_file():
                chosen = node_candidate
            elif fallback_cli.is_file():
                chosen = fallback_cli
            else:
                raise FileNotFoundError(
                    f"Pi Node bundle not found at {node_candidate}. "
                    f"Build it with: npm --prefix {pkg_dir} run build"
                )
        else:  # auto: prefer node-bundle when present, else bun-binary
            for cand in (node_candidate, bun_candidate, fallback_cli):
                if cand.is_file():
                    chosen = cand
                    break
            if chosen is None:
                raise FileNotFoundError(
                    f"No built Pi entrypoint found under {pkg_dir / 'dist'}. "
                    f"Build it with: npm --prefix {pkg_dir} run build"
                )

        git_head: str | None = None
        git_dirty: bool | None = None
        try:
            git_head = subprocess.check_output(
                ["git", "-C", str(repo_path), "rev-parse", "--short", "HEAD"],
                text=True,
                stderr=subprocess.DEVNULL,
            ).strip()
            status_out = subprocess.check_output(
                ["git", "-C", str(repo_path), "status", "--porcelain"],
                text=True,
                stderr=subprocess.DEVNULL,
            ).strip()
            git_dirty = bool(status_out)
        except (OSError, subprocess.SubprocessError):
            pass

        resolved_str = str(chosen.resolve())
        return resolved_str, {
            "pi_bin": resolved_str,
            "pi_repo": str(repo_path),
            "pi_git_head": git_head,
            "pi_git_dirty": git_dirty,
            "pi_flavor": detect_pi_flavor(resolved_str),
        }

    resolved_bin = str(Path(pi_bin).expanduser().resolve()) if os.path.sep in pi_bin else pi_bin
    return resolved_bin, {
        "pi_bin": resolved_bin,
        "pi_repo": None,
        "pi_git_head": None,
        "pi_git_dirty": None,
        "pi_flavor": detect_pi_flavor(resolved_bin),
    }


def add_common_args(parser: argparse.ArgumentParser, suite: str, *, work_repo: bool = False) -> None:
    parser.add_argument("--pike-bin", default=default_pike_bin(), help="Pike release binary (or PIKE_BIN)")
    parser.add_argument("--pi-bin", default=default_pi_bin(), help="Pi executable (or PI_BIN)")
    parser.add_argument(
        "--pi-repo",
        default=default_pi_repo(),
        help="Local Pi source repo checkout (resolves packages/coding-agent/dist/{bundle/cli.js,pi}; or PI_REPO)",
    )
    parser.add_argument(
        "--pi-flavor",
        choices=PI_FLAVORS,
        default=os.environ.get("PI_FLAVOR", "auto"),
        help="Pi binary flavor when --pi-repo is set: auto (default), node, or bun",
    )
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
    pi_bin_resolved, pi_meta = resolve_pi_target(
        args.pi_bin,
        pi_repo=getattr(args, "pi_repo", None),
        pi_flavor=getattr(args, "pi_flavor", "auto"),
    )
    module.PI_BIN = pi_bin_resolved
    module.PI_TARGET_META = pi_meta
    module.PIKE_REPO = str(REPO_ROOT)
    module.OUT_DIR = Path(args.output_dir).expanduser().resolve()
    if hasattr(module, "OUT_ROOT"):
        module.OUT_ROOT = module.OUT_DIR
    if work_repo:
        module.OPENCODE_REPO = str(Path(args.work_repo).expanduser().resolve())
