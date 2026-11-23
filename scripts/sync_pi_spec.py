#!/usr/bin/env python3
"""Sync or preview upstream pi Spec Snapshots from a local pi git checkout.

Usage:
  # Refresh pinned Spec Snapshots at the anchor tag in spec/pi/upstream.json:
  python3 scripts/sync_pi_spec.py

  # Preview drift against local pi HEAD without modifying repository files:
  python3 scripts/sync_pi_spec.py --check --ref HEAD

  # Upgrade anchor to a new pi release tag:
  python3 scripts/sync_pi_spec.py --ref v1.7.0
"""
import argparse
import json
import os
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_PI_REPO = pathlib.Path(
    os.environ.get('PIKE_PI_REPO') or (ROOT.parent.parent / 'pi')
)


def _git_show(pi_repo: pathlib.Path, ref: str, rel_path: str) -> bytes:
    return subprocess.check_output(
        ['git', '-C', str(pi_repo), 'show', f'{ref}:{rel_path}'],
        stderr=subprocess.PIPE,
    )


def _git_commit(pi_repo: pathlib.Path, ref: str) -> str:
    return subprocess.check_output(
        ['git', '-C', str(pi_repo), 'rev-parse', f'{ref}^{{commit}}'],
        stderr=subprocess.PIPE,
        text=True,
    ).strip()


def _diff_keys(old_raw: bytes, new_raw: bytes) -> tuple[list[str], list[str]]:
    old_props = set(json.loads(old_raw).get('properties', {}).keys())
    new_props = set(json.loads(new_raw).get('properties', {}).keys())
    return sorted(new_props - old_props), sorted(old_props - new_props)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        '--pi-repo',
        type=pathlib.Path,
        default=DEFAULT_PI_REPO,
        help=f'Path to local pi checkout (default: {DEFAULT_PI_REPO})',
    )
    parser.add_argument(
        '--ref',
        default=None,
        help='Upstream git ref (tag or commit) to read; defaults to spec/pi/upstream.json upstream_ref',
    )
    parser.add_argument(
        '--check',
        action='store_true',
        help='Dry-run comparison: report drift without writing files (exits non-zero if drifted)',
    )
    args = parser.parse_args()

    upstream_path = ROOT / 'spec' / 'pi' / 'upstream.json'
    upstream = json.loads(upstream_path.read_text(encoding='utf-8'))
    target_ref = args.ref or upstream['upstream_ref']

    if not args.pi_repo.is_dir():
        print(f'ERROR: pi checkout not found at {args.pi_repo}', file=sys.stderr)
        return 2

    try:
        target_commit = _git_commit(args.pi_repo, target_ref)
    except subprocess.CalledProcessError as exc:
        print(f'ERROR: failed to resolve ref {target_ref!r} in {args.pi_repo}: {exc.stderr.strip()}', file=sys.stderr)
        return 2

    drifted = False
    for entry in upstream['schemas']:
        name = entry['name']
        snap_path = ROOT / entry['snapshot_path']
        try:
            new_bytes = _git_show(args.pi_repo, target_ref, entry['upstream_path'])
        except subprocess.CalledProcessError as exc:
            print(
                f'ERROR: failed to read {entry["upstream_path"]} at {target_ref}: {exc.stderr.decode(errors="replace").strip()}',
                file=sys.stderr,
            )
            return 2

        old_bytes = snap_path.read_bytes() if snap_path.is_file() else b'{}'
        if old_bytes == new_bytes:
            print(f'OK: {name} snapshot matches {target_ref} ({target_commit[:12]})')
            continue

        drifted = True
        added, removed = _diff_keys(old_bytes, new_bytes)
        print(f'DRIFT: {name} differs from {target_ref} ({target_commit[:12]}): +{added} -{removed}')
        if not args.check:
            snap_path.parent.mkdir(parents=True, exist_ok=True)
            snap_path.write_bytes(new_bytes)
            print(f'UPDATED: {entry["snapshot_path"]}')

    if not args.check and (upstream['upstream_ref'] != target_ref or upstream['upstream_commit'] != target_commit):
        upstream['upstream_ref'] = target_ref
        upstream['upstream_commit'] = target_commit
        upstream_path.write_text(json.dumps(upstream, indent=2) + '\n', encoding='utf-8')
        print(f'UPDATED: spec/pi/upstream.json -> {target_ref} ({target_commit[:12]})')

    if args.check and drifted:
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
