"""Shared repository, C++ lexing, compdb, and worker utilities for check scripts."""
from concurrent.futures import ThreadPoolExecutor, as_completed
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


def resolve_tool(env_var, *candidates):
    override = os.environ.get(env_var, '').strip() if env_var else ''
    return override or next((path for c in candidates if (path := shutil.which(c))), None)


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
