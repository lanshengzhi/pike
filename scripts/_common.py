"""Shared repository, C++ lexing, compdb, and worker utilities for check scripts."""
import collections
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import json
import os
import pathlib
import re
import shlex
import shutil
import subprocess

ROOT = pathlib.Path(__file__).resolve().parent.parent

# Strip comments and string/char literals while preserving newlines so line numbers stay exact.
_CPP_NON_CODE = re.compile(
    r'//[^\n]*|/\*[\s\S]*?\*/'
    r'|(?:u8|[uUL])(?:R"([^\s()\\]{0,16})\([\s\S]*?\)\1"|"[^"\\]*(?:\\[\s\S][^"\\]*)*"|\'(?:\\.|[^\'\\\n])*\')'
    r'|R"([^\s()\\]{0,16})\([\s\S]*?\)\2"|"[^"\\]*(?:\\[\s\S][^"\\]*)*"|(?<![0-9A-Za-z_])\'(?:\\.|[^\'\\\n])*\''
)
_CPP_COMMENT = re.compile(r'//[^\n]*|/\*[\s\S]*?\*/')
_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)


def _preserve_newlines(match):
    return '\n' * match.group(0).count('\n')


def strip_comments(source):
    return _CPP_COMMENT.sub(_preserve_newlines, source)


def strip_comments_and_literals(source):
    return _CPP_NON_CODE.sub(_preserve_newlines, source)


def iter_includes(source, *, cleaned=None):
    """Yield (line_number, include_path) for every #include outside comments."""
    text = strip_comments(source) if cleaned is None else cleaned
    line_no, pos = 1, 0
    for m in _INCLUDE_RE.finditer(text):
        line_no += text.count('\n', pos, m.start())
        pos = m.start()
        yield line_no, m.group(1)


def resolve_build_dir(explicit, env_var):
    override = explicit or os.environ.get(env_var, '').strip()
    if override:
        return pathlib.Path(override)
    return next((p for p in (ROOT / 'build/dev', ROOT / 'build/clang')
                 if (p / 'compile_commands.json').is_file()), None)


def lint_tools_dir():
    """Venv that scripts/install-lint-tools.sh fills with the pinned lint tools."""
    override = os.environ.get('PIKE_TOOLS_DIR', '').strip()
    if override:
        return pathlib.Path(override)
    cache = os.environ.get('XDG_CACHE_HOME', '').strip()
    return (pathlib.Path(cache) if cache else pathlib.Path.home() / '.cache') / 'pike-tools'


def resolve_tool(env_var, *candidates, pinned=None):
    """Resolve a tool: explicit env override, then the pinned venv, then PATH."""
    override = os.environ.get(env_var, '').strip() if env_var else ''
    if override:
        return override
    if pinned:
        path = lint_tools_dir() / 'bin' / pinned
        if path.is_file() and os.access(path, os.X_OK):
            return str(path)
    return next((path for c in candidates if (path := shutil.which(c))), None)


def git(root, *args):
    return subprocess.run(['git', '-C', str(root), *args], capture_output=True)


def changed_paths(root, base_ref):
    base = [base_ref] if base_ref else []
    diff = git(root, 'diff', '-z', '--name-only', '--diff-filter=ACMR', *base)
    paths = set(os.fsdecode(diff.stdout).split('\0')) if diff.returncode == 0 else set()
    status = git(root, 'status', '--porcelain', '-z', '--untracked-files=all')
    if status.returncode == 0:
        entries = iter(os.fsdecode(status.stdout).split('\0'))
        for entry in entries:
            if len(entry) >= 4:
                paths.add(entry[3:])
                if any(code in entry[:2] for code in 'RC'):
                    next(entries, None)
    return sorted(paths - {''})


def collect_files(root, dirs, suffixes=('.cpp', '.hpp'), exclude_dirs=()):
    base_root = pathlib.Path(root).resolve()
    excluded = set(exclude_dirs)
    return sorted(
        p for d in dirs if (base_root / d).is_dir()
        for p in (base_root / d).rglob('*')
        if p.suffix in suffixes and p.is_file()
        and (not excluded or not (excluded & set(p.relative_to(base_root).parts)))
    )


def read_compile_commands(build_dir):
    if build_dir is None:
        return None
    cc_path = pathlib.Path(build_dir) / 'compile_commands.json'
    return json.loads(cc_path.read_text(encoding='utf-8')) if cc_path.is_file() else None


def entry_tokens(entry):
    args = entry.get('arguments')
    if isinstance(args, list) and args:
        return [str(a) for a in args]
    cmd = entry.get('command', '')
    return shlex.split(cmd) if cmd else []


def unwrap_launcher(tokens):
    idx = 0
    if len(tokens) >= 3 and pathlib.Path(tokens[0]).name == 'cmake' and tokens[1:3] == ['-E', 'env']:
        idx = 3
        while idx < len(tokens) and '=' in tokens[idx] and not tokens[idx].startswith('-'):
            idx += 1
    if idx < len(tokens) and pathlib.Path(tokens[idx]).name in ('ccache', 'sccache'):
        idx += 1
        while idx < len(tokens) and '=' in tokens[idx] and not tokens[idx].startswith('-'):
            idx += 1
    return idx


def atomic_write_text(path, content):
    path = pathlib.Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + '.tmp')
    tmp.write_text(content, encoding='utf-8')
    tmp.replace(path)


def parallel_results(worker, inputs, jobs, *, ordered=True):
    with ThreadPoolExecutor(max_workers=max(1, jobs)) as executor:
        if ordered:
            yield from executor.map(worker, inputs)
        else:
            for future in as_completed(executor.submit(worker, item) for item in inputs):
                yield future.result()


def resolve_include_path(including_file, inc_token, base_root):
    candidates = []
    if inc_token.startswith('pike/'):
        candidates.append(base_root / 'include' / inc_token)
    if inc_token.endswith(('.hpp', '.h')):
        candidates.extend((including_file.parent / inc_token, base_root / 'src' / inc_token))
    for cand in candidates:
        resolved = cand.resolve()
        if resolved.is_file():
            return resolved
    return None


def build_include_graphs(root=None, dirs=('include', 'src')):
    base_root = pathlib.Path(root or ROOT).resolve()
    forward, reverse = collections.defaultdict(list), collections.defaultdict(list)
    for fpath in collect_files(base_root, dirs):
        try:
            text = fpath.read_text(encoding='utf-8')
        except (OSError, UnicodeError):
            continue
        seen = set()
        for _, inc in iter_includes(text):
            target = resolve_include_path(fpath, inc, base_root)
            if target is not None and target not in seen:
                seen.add(target)
                forward[fpath].append(target)
                reverse[target].append(fpath)
    return forward, reverse


def transitive_headers(entry_path, forward_graph):
    visited, queue = set(), collections.deque(forward_graph.get(entry_path, ()))
    while queue:
        cur = queue.popleft()
        if cur not in visited:
            visited.add(cur)
            queue.extend(nxt for nxt in forward_graph.get(cur, ()) if nxt not in visited)
    return sorted(visited)


def file_sha256(path, memo):
    if path not in memo:
        try:
            memo[path] = hashlib.sha256(path.read_bytes()).hexdigest()
        except OSError:
            memo[path] = 'MISSING'
    return memo[path]


def read_tool_version(tool):
    try:
        res = subprocess.run([tool, '--version'], capture_output=True, text=True, check=False)
        return (res.stdout or res.stderr or tool).strip()
    except OSError:
        return tool


def cache_stamp_path(cache_dir, target_path, root=None):
    base_root = pathlib.Path(root or ROOT).resolve()
    resolved = pathlib.Path(target_path).resolve()
    rel = resolved.relative_to(base_root).as_posix() if resolved.is_relative_to(base_root) else str(resolved)
    return pathlib.Path(cache_dir) / f'{hashlib.sha256(rel.encode("utf-8")).hexdigest()[:24]}.ok'


def normalize_cache_paths(text, *, root=None, build_dir=None):
    """Replace machine/worktree-specific path prefixes so pass caches are portable."""
    if not text:
        return text
    replacements = []
    if build_dir is not None:
        replacements.append((str(pathlib.Path(build_dir).resolve()), '<BUILD>'))
    if root is not None:
        replacements.append((str(pathlib.Path(root).resolve()), '<ROOT>'))
    xdg = os.environ.get('XDG_CACHE_HOME', '').strip()
    home = os.environ.get('HOME', '').strip()
    fc_dir = pathlib.Path(xdg) / 'pike-fetchcontent' if xdg else (pathlib.Path(home) / '.cache/pike-fetchcontent' if home else None)
    if fc_dir is not None:
        replacements.append((str(fc_dir.resolve()), '<FC_CACHE>'))
    # Replace longest prefixes first (e.g. build_dir inside root).
    out = text
    for prefix, token in sorted(replacements, key=lambda item: -len(item[0])):
        if prefix:
            out = out.replace(prefix, token)
    return out


def memory_bounded_jobs(per_job_mb=1024, max_jobs=None):
    cpus = os.cpu_count() or 4
    limit = cpus if max_jobs is None else min(cpus, max_jobs)
    try:
        with open('/proc/meminfo', encoding='utf-8') as f:
            for line in f:
                if line.startswith('MemAvailable:'):
                    avail_kb = int(line.split()[1])
                    mem_jobs = max(1, avail_kb // (per_job_mb * 1024))
                    return min(limit, mem_jobs)
    except (OSError, ValueError):
        pass
    return max(1, limit)
