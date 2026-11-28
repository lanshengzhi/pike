#!/usr/bin/env python3
"""Enforce Pike's mechanical architecture rules from AGENTS.md."""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

# Strip comments and string/char literals while preserving newlines so line numbers stay exact.
_CPP_NON_CODE = re.compile(
    r'//[^\n]*'
    r'|/\*[\s\S]*?\*/'
    r'|(?:u8|[uUL])(?:'
    r'R"([^\s()\\]{0,16})\([\s\S]*?\)\1"'
    r'|"[^"\\]*(?:\\[\s\S][^"\\]*)*"'
    r'|\'(?:\\.|[^\'\\\n])*\''
    r')'
    r'|R"([^\s()\\]{0,16})\([\s\S]*?\)\2"'
    r'|"[^"\\]*(?:\\[\s\S][^"\\]*)*"'
    r'|(?<![0-9A-Za-z_])\'(?:\\.|[^\'\\\n])*\''
)
_CPP_COMMENT = re.compile(r'//[^\n]*|/\*[\s\S]*?\*/')
_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)

# Public headers under include/ may only include pike/ headers, C++ standard
# library headers (no '.' or '/'), standard C/POSIX system headers below, or an
# explicitly allowlisted public third-party type header. Every other third-party
# header (libcurl, utf8proc, md4c, glaze, etc.) stays in .cpp.
ALLOWED_PUBLIC_THIRD_PARTY_HEADERS = frozenset({
    'absl/container/inlined_vector.h',
})

ALLOWED_PUBLIC_SYSTEM_HEADERS = frozenset({
    'arpa/inet.h',
    'ctype.h',
    'dirent.h',
    'errno.h',
    'fcntl.h',
    'inttypes.h',
    'limits.h',
    'netinet/in.h',
    'poll.h',
    'pthread.h',
    'signal.h',
    'stdarg.h',
    'stdbool.h',
    'stddef.h',
    'stdint.h',
    'stdio.h',
    'stdlib.h',
    'string.h',
    'sys/epoll.h',
    'sys/eventfd.h',
    'sys/ioctl.h',
    'sys/socket.h',
    'sys/stat.h',
    'sys/types.h',
    'sys/wait.h',
    'termios.h',
    'time.h',
    'unistd.h',
})

TERMINAL_ESCAPE_RE = re.compile(
    r'\\x1[bB]|\\033|\\u001[bB]|\\e[\[\]()78]|\x1b'
)

SESSION_NO_ESCAPE_PREFIXES = (
    'src/session/',
    'include/pike/session/',
)

_MD_FENCE_RE = re.compile(r'^[ \t]*(`{3,}|~{3,})[^\n]*\n[\s\S]*?^[ \t]*\1[ \t]*$', re.MULTILINE)
_MD_INLINE_CODE_RE = re.compile(r'`[^`\n]+`')
_MD_LINK_RE = re.compile(r'\[[^\]]*\]\(([^)\n]+)\)')

FORBIDDEN_THREAD_HEADERS = frozenset({
    'thread',
    'mutex',
    'shared_mutex',
    'condition_variable',
    'future',
    'latch',
    'barrier',
    'semaphore',
    'stop_token',
})

# OffloadPool.cpp is the sole controlled worker-pool implementation file
# (ADR-0001); it may use <thread>, <mutex>, and <condition_variable>, while all
# other concurrency primitives (<future>, std::async, pthread_*, etc.) and all
# other translation units/headers remain strictly single-threaded.
OFFLOAD_POOL_IMPL_PATH = 'src/support/OffloadPool.cpp'
OFFLOAD_POOL_ALLOWED_THREAD_HEADERS = frozenset({
    'thread',
    'mutex',
    'condition_variable',
})

FORBIDDEN_THREAD_SYMBOLS = re.compile(
    r'\b(?:'
    r'pthread_create'
    r'|pthread_mutex_\w+'
    r'|pthread_cond_\w+'
    r'|pthread_rwlock_\w+'
    r'|pthread_spin_\w+'
    r')\b'
    r'|\bstd\s*::\s*(?:'
    r'thread|jthread|async|mutex|recursive_mutex|timed_mutex|'
    r'shared_mutex|condition_variable|condition_variable_any'
    r')\b'
)

FORBIDDEN_OFFLOAD_POOL_THREAD_SYMBOLS = re.compile(
    r'\b(?:'
    r'pthread_create'
    r'|pthread_mutex_\w+'
    r'|pthread_cond_\w+'
    r'|pthread_rwlock_\w+'
    r'|pthread_spin_\w+'
    r')\b'
    r'|\bstd\s*::\s*(?:'
    r'jthread|async|recursive_mutex|timed_mutex|'
    r'shared_mutex|condition_variable_any'
    r')\b'
)

# Canonical acyclic module dependency DAG (transitive closure of allowed
# include/pike/<subdir>/ dependencies per layer). Public header visibility is
# derived directly from the filesystem under include/pike/<subdir>/.
LAYER_ALLOWED_PIKE_SUBDIRS = {
    'support': frozenset({'support'}),
    'config': frozenset({'support', 'config'}),
    'ai': frozenset({'support', 'ai'}),
    'tools': frozenset({'support', 'config', 'ai', 'tools'}),
    'session': frozenset({'support', 'config', 'ai', 'tools', 'session'}),
    'frontend': frozenset({'support', 'config', 'ai', 'tools', 'session', 'frontend'}),
    'cli': frozenset({'support', 'config', 'ai', 'tools', 'session', 'frontend', 'cli'}),
    'tui': frozenset({'support', 'config', 'ai', 'tools', 'session', 'frontend', 'tui'}),
    'app': frozenset({'support', 'config', 'ai', 'tools', 'session', 'frontend', 'cli', 'tui'}),
}

TUI_ONLY_THIRD_PARTY_HEADERS = frozenset({'md4c.h', 'utf8proc.h'})

VERSION_SSOT_HEADER = 'include/pike/support/Version.hpp'
VERSION_MACRO_RE = re.compile(r'\bPIKE_VERSION_STRING\b')


def _preserve_newlines(match):
    return '\n' * match.group(0).count('\n')


def strip_comments(source):
    return _CPP_COMMENT.sub(_preserve_newlines, source)


def strip_comments_and_literals(source):
    return _CPP_NON_CODE.sub(_preserve_newlines, source)


def iter_includes(source, *, _cleaned=None):
    """Yield (line_number, include_path) for every #include outside comments."""
    cleaned = strip_comments(source) if _cleaned is None else _cleaned
    line_no = 1
    pos = 0
    for m in _INCLUDE_RE.finditer(cleaned):
        start = m.start()
        line_no += cleaned.count('\n', pos, start)
        pos = start
        yield line_no, m.group(1)


def classify_layer(rel_path):
    """Return the architectural layer name for a repo-relative path, or None."""
    parts = pathlib.PurePosixPath(rel_path).parts
    if len(parts) >= 3 and parts[0] == 'include' and parts[1] == 'pike':
        if parts[2] in LAYER_ALLOWED_PIKE_SUBDIRS:
            return parts[2]
    if len(parts) >= 2 and parts[0] == 'src':
        if parts[1] in LAYER_ALLOWED_PIKE_SUBDIRS:
            return parts[1]
    return None


def _is_allowed_public_include(inc):
    if inc.startswith('pike/'):
        return True
    if inc in ALLOWED_PUBLIC_THIRD_PARTY_HEADERS:
        return True
    if inc in ALLOWED_PUBLIC_SYSTEM_HEADERS:
        return True
    # Extensionless, slashless headers are C++ standard library headers
    # (<string>, <vector>, <cstdint>, <expected>, ...). Threading headers are
    # separately blocked by check_single_threaded.
    if '/' not in inc and '.' not in inc:
        return True
    return False


def check_header_hygiene(rel_path, source, *, _includes=None):
    errors = []
    p = pathlib.PurePosixPath(rel_path)
    if not (p.parts and p.parts[0] == 'include' and p.suffix == '.hpp'):
        return errors
    includes = iter_includes(source) if _includes is None else _includes
    for line_no, inc in includes:
        if not _is_allowed_public_include(inc):
            errors.append(
                f'{rel_path}:{line_no}: third-party header <{inc}> is not allowed in public header '
                f'(AGENTS.md: Header Hygiene; keep third-party headers in .cpp files or allowlist explicitly)'
            )
    return errors


def check_no_terminal_escapes(rel_path, source, *, _cleaned=None):
    errors = []
    if not any(rel_path.startswith(prefix) for prefix in SESSION_NO_ESCAPE_PREFIXES):
        return errors
    cleaned = strip_comments(source) if _cleaned is None else _cleaned
    for m in TERMINAL_ESCAPE_RE.finditer(cleaned):
        line_no = cleaned.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden terminal escape sequence "{m.group(0)}" in Headless Core '
            f'(AGENTS.md: Strict Layering / ADR-0002: pike_session knows nothing about terminal escape codes)'
        )
    return errors


def check_single_threaded(rel_path, source, *, _includes=None, _code_only=None):
    errors = []
    is_offload_pool = (rel_path == OFFLOAD_POOL_IMPL_PATH)
    includes = iter_includes(source) if _includes is None else _includes
    for line_no, inc in includes:
        if inc in FORBIDDEN_THREAD_HEADERS and not (
            is_offload_pool and inc in OFFLOAD_POOL_ALLOWED_THREAD_HEADERS
        ):
            errors.append(
                f'{rel_path}:{line_no}: forbidden threading header <{inc}> '
                f'(AGENTS.md: Single-Threaded Determinism / ADR-0001: all I/O runs on the single-threaded EventLoop; '
                f'worker threads are confined to OffloadPool.cpp)'
            )
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    sym_re = (
        FORBIDDEN_OFFLOAD_POOL_THREAD_SYMBOLS
        if is_offload_pool
        else FORBIDDEN_THREAD_SYMBOLS
    )
    for m in sym_re.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden threading primitive "{m.group(0)}" '
            f'(AGENTS.md: Single-Threaded Determinism / ADR-0001: single-threaded runtime; '
            f'worker threads are confined to OffloadPool.cpp)'
        )
    return errors


def _layer_display_name(layer):
    if layer == 'app':
        return layer
    return f'pike_{layer}'


def check_source_layering(rel_path, source, *, _includes=None, repo_root=ROOT):
    errors = []
    layer = classify_layer(rel_path)
    if layer is None:
        return errors
    allowed_subdirs = LAYER_ALLOWED_PIKE_SUBDIRS[layer]
    allowed_desc = ', '.join(sorted(allowed_subdirs))
    layer_label = _layer_display_name(layer)
    includes = iter_includes(source) if _includes is None else _includes
    rel_dir = (repo_root / rel_path).parent if repo_root is not None else None

    for line_no, inc in includes:
        inc_parts = pathlib.PurePosixPath(inc).parts
        if '..' in inc_parts or inc.startswith('src/'):
            errors.append(
                f'{rel_path}:{line_no}: forbidden parent/src traversal in #include "{inc}" '
                f'(include a public header under include/pike/<layer>/ instead)'
            )
            continue

        if inc in TUI_ONLY_THIRD_PARTY_HEADERS and layer != 'tui':
            errors.append(
                f'{rel_path}:{line_no}: layer {layer_label} must not include "{inc}" '
                f'(confined to pike_tui; see ADR-0004)'
            )
            continue

        if inc.startswith('pike/'):
            target_sub = inc_parts[1] if len(inc_parts) >= 3 else ''
            if target_sub not in allowed_subdirs:
                errors.append(
                    f'{rel_path}:{line_no}: layer {layer_label} must not include "{inc}" '
                    f'(allowed pike/* layers: {allowed_desc}; move shared contract to a lower layer)'
                )
            elif repo_root is not None and not (repo_root / 'include' / inc).is_file():
                errors.append(
                    f'{rel_path}:{line_no}: "{inc}" is not a public header under include/ '
                    f'(expose it under include/{inc} or keep usage inside its owning layer)'
                )
            continue

        if (
            rel_path.startswith('src/')
            and inc.endswith('.hpp')
            and not inc.startswith('glaze/')
            and rel_dir is not None
            and rel_dir.is_dir()
            and not (rel_dir / inc).is_file()
        ):
            errors.append(
                f'{rel_path}:{line_no}: private header "{inc}" does not belong to {rel_dir.relative_to(repo_root).as_posix()} '
                f'(move the interface to include/pike/<layer>/ if shared across layers)'
            )
    return errors


def check_version_macro_ssot(rel_path, source, *, _code_only=None):
    """Ban direct PIKE_VERSION_STRING usage outside include/pike/support/Version.hpp."""
    if rel_path == VERSION_SSOT_HEADER:
        return []
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    errors = []
    for m in VERSION_MACRO_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: direct PIKE_VERSION_STRING usage outside {VERSION_SSOT_HEADER} '
            f'(include "pike/support/Version.hpp" and use pike::kVersion)'
        )
    return errors


FORBIDDEN_RUN_UNTIL_RE = re.compile(r'\bRunUntil\b')
RUN_UNTIL_EXEMPT_PATHS = frozenset({
    'src/support/EventLoop.cpp',
    'include/pike/support/EventLoop.hpp',
})
RUN_UNTIL_BANNED_PREFIXES = (
    'src/support/',
    'src/config/',
    'src/ai/',
    'src/session/',
    'src/tools/',
    'include/pike/support/',
    'include/pike/config/',
    'include/pike/ai/',
    'include/pike/session/',
    'include/pike/tools/',
)


def check_no_run_until(rel_path, source, *, _code_only=None):
    errors = []
    if rel_path in RUN_UNTIL_EXEMPT_PATHS:
        return errors
    if not any(rel_path.startswith(prefix) for prefix in RUN_UNTIL_BANNED_PREFIXES):
        return errors
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_RUN_UNTIL_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden EventLoop::RunUntil call in core layer '
            f'(ADR-0001: co_await pike::Task<T> instead; RunUntil is confined to outer CLI/test boundaries)'
        )
    return errors


FORBIDDEN_BLOCKING_PROCESS_RE = re.compile(
    r'\b(?:fork|vfork|waitpid|waitid|popen|system)\s*\('
)
# Only ProcDriver (reactor-owned child spawning) and TuiApp (Ctrl+G interactive
# external editor while RawTerminal is suspended) may invoke fork/waitpid.
BLOCKING_PROCESS_EXEMPT_PATHS = frozenset({
    'src/support/ProcDriver.cpp',
    'src/tui/TuiApp.cpp',
})

FORBIDDEN_BLOCKING_WAIT_RE = re.compile(
    r'(?<![.\w>])(?:sleep|usleep|nanosleep|select|pselect|poll|ppoll|epoll_wait|epoll_pwait)\s*\('
)
BLOCKING_WAIT_EXEMPT_PATHS = frozenset({
    'src/support/EventLoop.cpp',
})

FORBIDDEN_THROWING_STDLIB_RE = re.compile(
    r'\bstd\s*::\s*(?:stoi|stol|stoll|stoul|stoull|stof|stod|stold|regex|wregex|smatch|cmatch)\b'
)
_FS_CALL_RE = re.compile(
    r'\b(?:std\s*::\s*filesystem|fs)\s*::\s*([a-z_]+)\s*\('
)
# Minimum argument count for the non-throwing (std::error_code&) overload of
# each std::filesystem free function. Calling with fewer arguments invokes the
# throwing overload, which calls std::terminate() under -fno-exceptions.
FS_MIN_NONTHROWING_ARGS = {
    'current_path': 1,
    'temp_directory_path': 1,
    'exists': 2,
    'is_directory': 2,
    'is_regular_file': 2,
    'is_symlink': 2,
    'file_size': 2,
    'create_directory': 2,
    'create_directories': 2,
    'remove': 2,
    'remove_all': 2,
    'canonical': 2,
    'weakly_canonical': 2,
    'absolute': 2,
    'relative': 2,
    'proximate': 2,
    'status': 2,
    'symlink_status': 2,
    'read_symlink': 2,
    'space': 2,
    'hard_link_count': 2,
    'last_write_time': 2,
    'rename': 3,
    'equivalent': 3,
    'resize_file': 3,
    'copy': 3,
    'copy_file': 3,
    'permissions': 3,
}

_BARE_NOLINT_RE = re.compile(r'\bNOLINT(?:NEXTLINE|BEGIN)?\b(?!\s*\([^)\n]+\))')

FORBIDDEN_C_ASSERT_HEADERS = frozenset({'cassert', 'assert.h'})
FORBIDDEN_C_ASSERT_RE = re.compile(r'(?<![.\w>])assert\s*\(')

# C++ Core Guidelines CP.51: capturing lambda coroutines store only a pointer to
# the lambda closure object, causing stack-use-after-scope if a temporary lambda
# suspends. Pass state as explicit coroutine parameters on a `[]` lambda or
# dedicated coroutine function instead.
FORBIDDEN_CAPTURING_CORO_LAMBDA_RE = re.compile(
    r'\[\s*[^\s\]]+[^\]]*\]\s*(?:\([^)]*\))?\s*(?:mutable\s+)?(?:noexcept\s+)?->\s*(?:pike\s*::\s*)?Task\b'
)

FORBIDDEN_RAW_NEW_RE = re.compile(r'\bnew\b')
FORBIDDEN_RAW_DELETE_RE = re.compile(r'\bdelete\b')
FORBIDDEN_C_ALLOC_RE = re.compile(
    r'(?<![.\w>])(?:\(\s*)?(?:(?:std)?\s*::\s*)?(?:malloc|calloc|realloc|free)(?:\s*\))?\s*\('
)
FORBIDDEN_RAW_CLOSE_RE = re.compile(
    r'(?<![.\w>])(?:\(\s*)?(?:::\s*)?close(?:\s*\))?\s*\('
)
FORBIDDEN_RAW_FOPEN_RE = re.compile(
    r'(?<![.\w>])(?:\(\s*)?(?:(?:std)?\s*::\s*)?(?:fopen|fclose)(?:\s*\))?\s*\('
)
FORBIDDEN_IGNORED_CHMOD_RE = re.compile(
    r'(?:\(\s*void\s*\)|static_cast\s*<\s*void\s*>\s*\()\s*(?:::\s*)?f?chmod\s*\('
)
FORBIDDEN_IGNORED_REGISTER_FD_RE = re.compile(
    r'(?:\(\s*void\s*\)|static_cast\s*<\s*void\s*>\s*\()\s*(?:[A-Za-z_]\w*(?:\.|->))?RegisterFd\s*\('
)
FORBIDDEN_IGNORED_FCNTL_SETFL_RE = re.compile(
    r'(?:\(\s*void\s*\)|static_cast\s*<\s*void\s*>\s*\()\s*(?:::\s*)?fcntl\s*\([^;\n]*\bF_SETFL\b'
)
REACTOR_IO_PREFIXES = (
    'src/cli/',
    'src/frontend/',
    'src/support/',
    'src/tui/',
)
FORBIDDEN_UNREDACTED_PARSE_ERROR_PREFIXES = (
    'src/cli/',
    'src/frontend/',
)
FORBIDDEN_GLZ_FORMAT_ERROR_RE = re.compile(r'\bglz\s*::\s*format_error\s*\(')
ORPHAN_PUBLIC_HEADER_ALLOWLIST = frozenset({
    'include/pike/support/Overloaded.hpp',
})
FORBIDDEN_SHARED_BOOL_ALIVE_RE = re.compile(
    r'\b(?:std\s*::\s*)?shared_ptr\s*<\s*bool\s*>\s+[A-Za-z_]*alive\w*\b'
)

RAW_FD_EXEMPT_PATHS = frozenset({
    'include/pike/support/UniqueFd.hpp',
    'src/support/ProcDriver.cpp',
})
RAW_FILE_EXEMPT_PATHS = frozenset({
    'include/pike/support/UniqueFd.hpp',
})

_TEST_CASE_RE = re.compile(
    r'\bTEST_CASE\s*\(((?:\s*"(?:\\.|[^"\\])*")+)\s*\)'
)
_STRING_PART_RE = re.compile(r'"((?:\\.|[^"\\])*)"')


_FS_DIR_ITER_RE = re.compile(
    r'\b(?:std\s*::\s*filesystem|fs)\s*::\s*(recursive_directory_iterator|directory_iterator)'
    r'(?:\s+[A-Za-z_]\w*)?\s*([({])'
)


def _count_call_args(source, open_delim_index):
    """Count top-level comma-separated arguments starting at '(' or '{', or return None if unbalanced."""
    open_ch = source[open_delim_index]
    depth_paren = 1 if open_ch == '(' else 0
    depth_brace = 1 if open_ch == '{' else 0
    depth_bracket = 0
    has_token = False
    commas = 0
    i = open_delim_index + 1
    n = len(source)
    while i < n:
        ch = source[i]
        if ch == '(':
            depth_paren += 1
            has_token = True
        elif ch == ')':
            depth_paren -= 1
            if open_ch == '(' and depth_paren == 0:
                return (commas + 1) if has_token else 0
            depth_paren = max(0, depth_paren)
        elif ch == '{':
            depth_brace += 1
            has_token = True
        elif ch == '}':
            depth_brace -= 1
            if open_ch == '{' and depth_brace == 0:
                return (commas + 1) if has_token else 0
            depth_brace = max(0, depth_brace)
        elif ch == '[':
            depth_bracket += 1
            has_token = True
        elif ch == ']':
            depth_bracket = max(0, depth_bracket - 1)
        elif ch == ',' and (depth_paren + depth_brace) == 1 and depth_bracket == 0:
            commas += 1
        elif not ch.isspace():
            has_token = True
        i += 1
    return None


def check_no_blocking_process_calls(rel_path, source, *, _code_only=None):
    errors = []
    if rel_path in BLOCKING_PROCESS_EXEMPT_PATHS:
        return errors
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_BLOCKING_PROCESS_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        sym = m.group(0).rstrip('(').strip()
        errors.append(
            f'{rel_path}:{line_no}: forbidden blocking process call "{sym}()" outside ProcDriver '
            f'(ADR-0001: spawn subprocesses via ProcDriver on EventLoop)'
        )
    return errors


def check_no_blocking_wait_calls(rel_path, source, *, _code_only=None):
    errors = []
    if rel_path in BLOCKING_WAIT_EXEMPT_PATHS:
        return errors
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_BLOCKING_WAIT_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        sym = m.group(0).rstrip('(').strip()
        errors.append(
            f'{rel_path}:{line_no}: forbidden blocking wait call "{sym}()" outside EventLoop '
            f'(ADR-0001: suspend via EventLoop timers/fd watches and co_await)'
        )
    return errors


def check_no_throwing_stdlib(rel_path, source, *, _includes=None, _code_only=None):
    errors = []
    includes = iter_includes(source) if _includes is None else _includes
    for line_no, inc in includes:
        if inc == 'regex':
            errors.append(
                f'{rel_path}:{line_no}: forbidden throwing header <regex> under -fno-exceptions '
                f'(AGENTS.md: No Exceptions / No RTTI: throwing stdlib APIs abort under -fno-exceptions)'
            )
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_THROWING_STDLIB_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden throwing stdlib symbol "{m.group(0)}" under -fno-exceptions '
            f'(AGENTS.md: No Exceptions / No RTTI: use std::from_chars or explicit parsing instead)'
        )
    for m in _FS_CALL_RE.finditer(code_only):
        fn = m.group(1)
        min_args = FS_MIN_NONTHROWING_ARGS.get(fn)
        if min_args is None:
            continue
        argc = _count_call_args(code_only, m.end() - 1)
        if argc is not None and argc < min_args:
            line_no = code_only.count('\n', 0, m.start()) + 1
            errors.append(
                f'{rel_path}:{line_no}: throwing std::filesystem::{fn}() overload without std::error_code '
                f'(AGENTS.md: No Exceptions / No RTTI: pass std::error_code so filesystem errors do not abort under -fno-exceptions)'
            )
    for m in _FS_DIR_ITER_RE.finditer(code_only):
        ctor = m.group(1)
        argc = _count_call_args(code_only, m.end() - 1)
        if argc == 1:
            line_no = code_only.count('\n', 0, m.start()) + 1
            errors.append(
                f'{rel_path}:{line_no}: throwing 1-argument std::filesystem::{ctor} constructor without std::error_code '
                f'(AGENTS.md: No Exceptions / No RTTI: pass std::error_code so filesystem errors do not abort under -fno-exceptions)'
            )
    return errors


def check_no_bare_nolint(rel_path, source):
    errors = []
    if 'NOLINT' not in source:
        return errors
    for m in _CPP_COMMENT.finditer(source):
        comment = m.group(0)
        for nm in _BARE_NOLINT_RE.finditer(comment):
            line_no = source.count('\n', 0, m.start() + nm.start()) + 1
            errors.append(
                f'{rel_path}:{line_no}: bare "{nm.group(0)}" without explicit check name '
                f'(specify checks explicitly, e.g. NOLINT(check-name))'
            )
    return errors


def check_no_c_assert(rel_path, source, *, _includes=None, _code_only=None):
    """Ban <cassert>/<assert.h> and bare assert() calls in src/ and include/."""
    errors = []
    includes = iter_includes(source) if _includes is None else _includes
    for line_no, inc in includes:
        if inc in FORBIDDEN_C_ASSERT_HEADERS:
            errors.append(
                f'{rel_path}:{line_no}: forbidden C assert header <{inc}> '
                f'(High-SNR Diagnostics / -fno-exceptions: return pike::Fail / pike::Status instead of assert)'
            )
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_C_ASSERT_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden bare assert() call '
            f'(High-SNR Diagnostics / -fno-exceptions: assert() vanishes under -DNDEBUG or aborts '
            f'without structured ErrorCode/frames; return pike::Fail instead)'
        )
    return errors


def check_no_capturing_coroutine_lambdas(rel_path, source, *, _code_only=None):
    """Ban capturing lambda coroutines (C++ Core Guidelines CP.51)."""
    errors = []
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_CAPTURING_CORO_LAMBDA_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden capturing lambda coroutine (C++ Core Guidelines CP.51: '
            f'capturing lambda closures dangle across suspension; use a captureless [] lambda with '
            f'explicit parameters or pass Task directly to StartTask)'
        )
    return errors


def check_no_raw_heap_management(rel_path, source, *, _code_only=None):
    """Ban raw new/delete and C heap allocators (malloc/calloc/realloc/free) in src/ and include/."""
    errors = []
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_RAW_NEW_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden raw "new" expression '
            f'(use std::make_unique / std::make_shared / value semantics instead)'
        )
    for m in FORBIDDEN_RAW_DELETE_RE.finditer(code_only):
        if code_only[:m.start()].rstrip().endswith('='):
            continue
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden raw "delete" expression '
            f'(use RAII smart pointers instead of manual delete)'
        )
    for m in FORBIDDEN_C_ALLOC_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        sym = m.group(0).rstrip('(').strip()
        errors.append(
            f'{rel_path}:{line_no}: forbidden C heap allocator "{sym}()" '
            f'(use std::vector / std::string / std::unique_ptr instead)'
        )
    return errors


def check_no_raw_fd_or_file_handles(rel_path, source, *, _code_only=None):
    """Ban direct ::close() and fopen()/fclose() outside RAII wrapper primitives."""
    errors = []
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    if rel_path not in RAW_FD_EXEMPT_PATHS:
        for m in FORBIDDEN_RAW_CLOSE_RE.finditer(code_only):
            line_no = code_only.count('\n', 0, m.start()) + 1
            errors.append(
                f'{rel_path}:{line_no}: forbidden raw close() call outside UniqueFd / ProcDriver '
                f'(manage POSIX file descriptors with pike::UniqueFd)'
            )
    if rel_path not in RAW_FILE_EXEMPT_PATHS:
        for m in FORBIDDEN_RAW_FOPEN_RE.finditer(code_only):
            line_no = code_only.count('\n', 0, m.start()) + 1
            sym = m.group(0).rstrip('(').strip()
            errors.append(
                f'{rel_path}:{line_no}: forbidden raw "{sym}()" call outside UniqueFd.hpp '
                f'(manage FILE* streams with pike::OpenFile / pike::UniqueFile / pike::CloseFile)'
            )
    return errors


def check_no_ignored_permission_syscalls(rel_path, source, *, _code_only=None):
    """Ban silently discarding chmod()/fchmod() errors (ADR-0005 Decision 5)."""
    errors = []
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_IGNORED_CHMOD_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: ignored chmod()/fchmod() return value '
            f'(ADR-0005: check the return code and fail closed with errno)'
        )
    return errors


def check_no_ignored_io_setup(rel_path, source, *, _code_only=None):
    """Ban silently discarding RegisterFd() or reactor fcntl(..., F_SETFL, ...) errors (ADR-0001 / ADR-0005)."""
    errors = []
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_IGNORED_REGISTER_FD_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: ignored RegisterFd() return value '
            f'(ADR-0001 / ADR-0005: check the Status and fail closed so queued I/O is never stranded)'
        )
    if rel_path.startswith(REACTOR_IO_PREFIXES):
        for m in FORBIDDEN_IGNORED_FCNTL_SETFL_RE.finditer(code_only):
            line_no = code_only.count('\n', 0, m.start()) + 1
            errors.append(
                f'{rel_path}:{line_no}: ignored fcntl(..., F_SETFL, ...) return value '
                f'(ADR-0001 / ADR-0005: verify O_NONBLOCK setup or fail closed with errno)'
            )
    return errors


def check_no_unredacted_parse_errors(rel_path, source, *, _code_only=None):
    """Ban echoing raw input payloads via glz::format_error() in CLI/frontend wire boundaries (ADR-0005)."""
    errors = []
    if not rel_path.startswith(FORBIDDEN_UNREDACTED_PARSE_ERROR_PREFIXES):
        return errors
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_GLZ_FORMAT_ERROR_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden glz::format_error() in external wire/CLI boundary '
            f'(ADR-0005: emit a redacted diagnostic without echoing raw input bytes)'
        )
    return errors


def check_no_orphan_public_headers(source_entries):
    """Ensure every public header under include/pike/ is included by production code or another public header."""
    public_headers = set()
    included_pike_headers = set()
    for rel_path, source in source_entries:
        if rel_path.startswith('include/pike/') and rel_path.endswith('.hpp'):
            public_headers.add(rel_path)
        for _, inc in iter_includes(source):
            if inc.startswith('pike/'):
                target = 'include/' + inc
                if target != rel_path:
                    included_pike_headers.add(target)

    errors = []
    for hdr in sorted(public_headers):
        if hdr in ORPHAN_PUBLIC_HEADER_ALLOWLIST:
            continue
        if hdr not in included_pike_headers:
            errors.append(
                f'{hdr}: orphan public header with no production include under include/ or src/ '
                f'(remove dead code or wire it into a production module)'
            )
    return errors


def check_no_shared_bool_liveness_guard(rel_path, source, *, _code_only=None):
    """Ban hand-rolled shared_ptr<bool> owner-liveness tokens in favor of LifetimeOwner/WeakHandle."""
    errors = []
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_SHARED_BOOL_ALIVE_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden shared_ptr<bool> liveness token "{m.group(0)}" '
            f'(use pike::LifetimeOwner<T> and pike::WeakHandle<T> from pike/support/LifetimeGuard.hpp)'
        )
    return errors


def check_duplicate_test_cases(test_sources):
    """Detect duplicate doctest TEST_CASE names across tests/**/*.cpp."""
    errors = []
    seen = {}
    for rel_path, source in test_sources:
        if 'TEST_CASE' not in source:
            continue
        cleaned = strip_comments(source)
        line_no = 1
        pos = 0
        for m in _TEST_CASE_RE.finditer(cleaned):
            start = m.start()
            line_no += cleaned.count('\n', pos, start)
            pos = start
            name = ''.join(_STRING_PART_RE.findall(m.group(1)))
            loc = f'{rel_path}:{line_no}'
            if name in seen:
                errors.append(
                    f'{loc}: duplicate TEST_CASE name "{name}" (first defined at {seen[name]})'
                )
            else:
                seen[name] = loc
    return errors


def check_source_file(rel_path, source):
    cleaned = strip_comments(source)
    includes = list(iter_includes(source, _cleaned=cleaned))
    code_only = strip_comments_and_literals(source)
    errors = []
    errors.extend(check_header_hygiene(rel_path, source, _includes=includes))
    errors.extend(check_single_threaded(rel_path, source, _includes=includes, _code_only=code_only))
    errors.extend(check_no_blocking_process_calls(rel_path, source, _code_only=code_only))
    errors.extend(check_no_blocking_wait_calls(rel_path, source, _code_only=code_only))
    errors.extend(check_no_throwing_stdlib(rel_path, source, _includes=includes, _code_only=code_only))
    errors.extend(check_no_c_assert(rel_path, source, _includes=includes, _code_only=code_only))
    errors.extend(check_no_capturing_coroutine_lambdas(rel_path, source, _code_only=code_only))
    errors.extend(check_no_raw_heap_management(rel_path, source, _code_only=code_only))
    errors.extend(check_no_raw_fd_or_file_handles(rel_path, source, _code_only=code_only))
    errors.extend(check_no_ignored_permission_syscalls(rel_path, source, _code_only=code_only))
    errors.extend(check_no_ignored_io_setup(rel_path, source, _code_only=code_only))
    errors.extend(check_no_unredacted_parse_errors(rel_path, source, _code_only=code_only))
    errors.extend(check_no_shared_bool_liveness_guard(rel_path, source, _code_only=code_only))
    errors.extend(check_no_bare_nolint(rel_path, source))
    errors.extend(check_source_layering(rel_path, source, _includes=includes))
    errors.extend(check_version_macro_ssot(rel_path, source, _code_only=code_only))
    errors.extend(check_no_run_until(rel_path, source, _code_only=code_only))
    errors.extend(check_no_terminal_escapes(rel_path, source, _cleaned=cleaned))
    return errors


def check_markdown_links(rel_path, markdown_text, repo_root=ROOT):
    """Verify relative file links in Markdown docs resolve to existing paths."""
    errors = []
    cleaned = _MD_FENCE_RE.sub(_preserve_newlines, markdown_text)
    cleaned = _MD_INLINE_CODE_RE.sub(lambda m: ' ' * len(m.group(0)), cleaned)
    base_dir = (repo_root / rel_path).parent
    for m in _MD_LINK_RE.finditer(cleaned):
        raw_target = m.group(1).strip()
        if not raw_target:
            continue
        # Strip optional title: [text](path "title")
        if raw_target.startswith('<') and '>' in raw_target:
            target = raw_target[1:raw_target.index('>')].strip()
        else:
            target = raw_target.split()[0]
        if (
            not target
            or target.startswith('#')
            or re.match(r'^[a-zA-Z][a-zA-Z0-9+.-]*:', target)
        ):
            continue
        path_part = target.split('#', 1)[0].split('?', 1)[0]
        if not path_part:
            continue
        resolved = (base_dir / path_part).resolve()
        if not resolved.exists():
            line_no = cleaned.count('\n', 0, m.start()) + 1
            errors.append(
                f'{rel_path}:{line_no}: broken relative link "{target}" '
                f'(target does not exist)'
            )
    return errors


_ADR_FILE_RE = re.compile(r'^(\d{4})-[a-z0-9-]+\.md$')
_ADR_STATUS_RE = re.compile(r'^[ \t]*-?[ \t]*Status:[ \t]*(\S+)', re.MULTILINE)
_ADR_REF_RE = re.compile(r'\bADR-(\d{4})\b')

FORBIDDEN_LEGACY_DEBT_RE = re.compile(
    r'\b(?:'
    r'ftxui'
    r'|magpie\w*'
    r'|codemode'
    r'|quickjs'
    r'|PiStopReason'
    r'|pi-tui'
    r'|pi\s+v\d+\.\d+'
    r'|pi\s+parity'
    r"|pi's"
    r'|like\s+pi'
    r'|aligned\s+with\s+pi'
    r'|matching\s+pi'
    r'|JSONL\s+v3'
    r'|Slice\s+\d+'
    r'|JournalWriter'
    r')\b',
    re.IGNORECASE,
)


def collect_accepted_adrs(repo_root=ROOT):
    """Return (frozenset_of_4digit_ids, errors) for docs/adr/*.md."""
    errors = []
    adr_dir = repo_root / 'docs' / 'adr'
    if not adr_dir.is_dir():
        return frozenset(), [f'docs/adr: directory does not exist under {repo_root}']
    seen = {}
    for path in sorted(adr_dir.iterdir()):
        if not path.is_file() or path.suffix != '.md':
            continue
        rel_path = path.relative_to(repo_root).as_posix()
        m = _ADR_FILE_RE.match(path.name)
        if not m:
            errors.append(
                f'{rel_path}: ADR filename must match NNNN-kebab-case.md'
            )
            continue
        adr_id = m.group(1)
        if adr_id in seen:
            errors.append(
                f'{rel_path}: duplicate ADR-{adr_id} (first defined at {seen[adr_id]})'
            )
            continue
        try:
            text = path.read_text(encoding='utf-8')
        except (OSError, UnicodeError) as exc:
            errors.append(f'{rel_path}: {exc}')
            continue
        sm = _ADR_STATUS_RE.search(text)
        status = sm.group(1).strip() if sm else ''
        if status != 'accepted':
            errors.append(
                f'{rel_path}: ADR-{adr_id} must have "Status: accepted" (got {status!r}; '
                f'delete superseded/deprecated ADRs rather than retaining historical baggage)'
            )
            continue
        seen[adr_id] = rel_path
    return frozenset(seen.keys()), errors


def check_adr_references(rel_path, text, valid_adr_ids):
    """Ensure every ADR-NNNN citation resolves to an accepted ADR in docs/adr/."""
    errors = []
    if 'ADR-' not in text:
        return errors
    valid_list = ', '.join(f'ADR-{i}' for i in sorted(valid_adr_ids)) or 'none'
    for m in _ADR_REF_RE.finditer(text):
        adr_id = m.group(1)
        if adr_id not in valid_adr_ids:
            line_no = text.count('\n', 0, m.start()) + 1
            errors.append(
                f'{rel_path}:{line_no}: reference to non-existent or superseded ADR-{adr_id} '
                f'(accepted ADRs: {valid_list})'
            )
    return errors


def check_no_legacy_debt_tokens(rel_path, text):
    """Ban historical debt / compatibility-era tokens across code, tests, and docs."""
    errors = []
    for m in FORBIDDEN_LEGACY_DEBT_RE.finditer(text):
        line_no = text.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden historical debt token "{m.group(0)}" '
            f'(AGENTS.md: SSOT & snake_case Contracts / ADR-0005: keep codebase free of legacy compatibility traces)'
        )
    return errors


_CMAKE_COMMENT_RE = re.compile(r'#[^\n]*')
_CMAKE_ALLOWED_LAYER_RE = re.compile(
    r'^\s*set\(\s*_allowed_pike_([a-z_]+)\s+([^)]*)\)', re.MULTILINE
)


def check_cmake_layer_dag_sync(rel_path, cmake_text):
    """Ensure ArchitectureBoundary.cmake and LAYER_ALLOWED_PIKE_SUBDIRS stay in exact 1:1 sync."""
    errors = []
    cleaned = _CMAKE_COMMENT_RE.sub(_preserve_newlines, cmake_text)
    cmake_layers = {}
    for m in _CMAKE_ALLOWED_LAYER_RE.finditer(cleaned):
        layer = m.group(1)
        if layer in cmake_layers:
            line_no = cleaned.count('\n', 0, m.start()) + 1
            errors.append(
                f'{rel_path}:{line_no}: duplicate _allowed_pike_{layer} definition'
            )
            continue
        raw_deps = m.group(2).strip()
        deps = set()
        if raw_deps and raw_deps != '""':
            for tok in raw_deps.split():
                tok = tok.strip('"')
                if tok.startswith('pike_'):
                    deps.add(tok.removeprefix('pike_'))
                elif tok:
                    deps.add(tok)
        cmake_layers[layer] = frozenset(deps)

    expected_layers = {
        layer: frozenset(allowed - {layer})
        for layer, allowed in LAYER_ALLOWED_PIKE_SUBDIRS.items()
        if layer != 'app'
    }

    for layer in sorted(set(expected_layers) | set(cmake_layers)):
        if layer not in cmake_layers:
            errors.append(
                f'{rel_path}: missing _allowed_pike_{layer} definition '
                f'(must match LAYER_ALLOWED_PIKE_SUBDIRS in scripts/check_architecture_rules.py)'
            )
            continue
        if layer not in expected_layers:
            errors.append(
                f'{rel_path}: unexpected _allowed_pike_{layer} definition not in LAYER_ALLOWED_PIKE_SUBDIRS'
            )
            continue
        if cmake_layers[layer] != expected_layers[layer]:
            errors.append(
                f'{rel_path}: _allowed_pike_{layer} ({sorted(cmake_layers[layer])}) drifted from '
                f'LAYER_ALLOWED_PIKE_SUBDIRS[{layer!r}] ({sorted(expected_layers[layer])})'
            )
    return errors


def main():
    errors = []
    valid_adr_ids, adr_errors = collect_accepted_adrs(ROOT)
    errors.extend(adr_errors)

    source_paths = sorted(
        p for directory in ('include', 'src')
        for p in (ROOT / directory).rglob('*')
        if p.suffix in ('.cpp', '.hpp')
    )
    source_entries = []
    for path in source_paths:
        rel_path = path.relative_to(ROOT).as_posix()
        try:
            content = path.read_text(encoding='utf-8')
        except (OSError, UnicodeError) as exc:
            errors.append(f'{rel_path}: {exc}')
            continue
        source_entries.append((rel_path, content))
        errors.extend(check_source_file(rel_path, content))
        errors.extend(check_adr_references(rel_path, content, valid_adr_ids))
        errors.extend(check_no_legacy_debt_tokens(rel_path, content))
    errors.extend(check_no_orphan_public_headers(source_entries))

    markdown_paths = [
        p for p in (ROOT / 'AGENTS.md', ROOT / 'README.md', ROOT / 'GLOSSARY.md')
        if p.exists()
    ] + sorted((ROOT / 'docs').rglob('*.md'))
    for md_path in markdown_paths:
        rel_md = md_path.relative_to(ROOT).as_posix()
        try:
            md_text = md_path.read_text(encoding='utf-8')
        except (OSError, UnicodeError) as exc:
            errors.append(f'{rel_md}: {exc}')
            continue
        errors.extend(check_markdown_links(rel_md, md_text, ROOT))
        errors.extend(check_adr_references(rel_md, md_text, valid_adr_ids))
        errors.extend(check_no_legacy_debt_tokens(rel_md, md_text))

    test_paths = sorted(
        p for p in (ROOT / 'tests').rglob('*')
        if p.suffix in ('.cpp', '.hpp')
    ) if (ROOT / 'tests').exists() else []
    test_sources = []
    for test_path in test_paths:
        rel_test = test_path.relative_to(ROOT).as_posix()
        try:
            test_text = test_path.read_text(encoding='utf-8')
            if test_path.suffix == '.cpp':
                test_sources.append((rel_test, test_text))
            errors.extend(check_no_capturing_coroutine_lambdas(rel_test, test_text))
            errors.extend(check_version_macro_ssot(rel_test, test_text))
            errors.extend(check_adr_references(rel_test, test_text, valid_adr_ids))
            errors.extend(check_no_legacy_debt_tokens(rel_test, test_text))
        except (OSError, UnicodeError) as exc:
            errors.append(f'{rel_test}: {exc}')
    errors.extend(check_duplicate_test_cases(test_sources))

    build_and_ci_paths = [
        p for p in (ROOT / 'CMakeLists.txt',) if p.exists()
    ]
    if (ROOT / 'cmake').is_dir():
        build_and_ci_paths.extend(sorted((ROOT / 'cmake').rglob('*.cmake')))
    if (ROOT / '.github').is_dir():
        build_and_ci_paths.extend(sorted((ROOT / '.github').rglob('*.yml')))
    for extra_path in build_and_ci_paths:
        rel_extra = extra_path.relative_to(ROOT).as_posix()
        try:
            extra_text = extra_path.read_text(encoding='utf-8')
        except (OSError, UnicodeError) as exc:
            errors.append(f'{rel_extra}: {exc}')
            continue
        errors.extend(check_adr_references(rel_extra, extra_text, valid_adr_ids))
        errors.extend(check_no_legacy_debt_tokens(rel_extra, extra_text))
        if rel_extra == 'cmake/ArchitectureBoundary.cmake':
            errors.extend(check_cmake_layer_dag_sync(rel_extra, extra_text))

    self_rel = pathlib.Path(__file__).resolve().relative_to(ROOT).as_posix()
    self_text = pathlib.Path(__file__).resolve().read_text(encoding='utf-8')
    errors.extend(check_adr_references(self_rel, self_text, valid_adr_ids))

    if errors:
        for err in errors:
            print(err, file=sys.stderr)
        return 1
    print(
        f'PASS: architecture rules ({len(source_paths)} source files + '
        f'{len(test_paths)} test files + {len(markdown_paths)} markdown docs)'
    )
    return 0


if __name__ == '__main__':
    sys.exit(main())
