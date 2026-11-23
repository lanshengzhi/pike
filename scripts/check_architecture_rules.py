#!/usr/bin/env python3
"""Enforce Pike's mechanical architecture rules from AGENTS.md and docs/module-dependencies.md."""
from dataclasses import dataclass
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

# Strip comments and string/char literals while preserving newlines so line numbers stay exact.
_CPP_NON_CODE = re.compile(
    r'//[^\n]*'
    r'|/\*[\s\S]*?\*/'
    r'|R"([^\s()\\]{0,16})\([\s\S]*?\)\1"'
    r'|"[^"\\]*(?:\\[\s\S][^"\\]*)*"'
    r'|\'[^\'\\]*(?:\\[\s\S][^\'\\]*)*\''
    r'|(?:u8|[uUL])(?:'
    r'R"([^\s()\\]{0,16})\([\s\S]*?\)\2"'
    r'|"[^"\\]*(?:\\[\s\S][^"\\]*)*"'
    r'|\'[^\'\\]*(?:\\[\s\S][^\'\\]*)*\''
    r')'
)
_CPP_COMMENT = re.compile(r'//[^\n]*|/\*[\s\S]*?\*/')
_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)

# Public headers under include/ may only include pike/ headers, C++ standard
# library headers (no '.' or '/'), standard C/POSIX system headers below, or an
# explicitly allowlisted public third-party type header. Every other third-party
# header (libcurl, quickjs, utf8proc, md4c, glaze, etc.) stays in .cpp.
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

LAYER_FORBIDDEN_INCLUDE_PREFIXES = {
    'support': (
        'pike/config/',
        'pike/ai/',
        'pike/tools/',
        'pike/session/',
        'pike/cli/',
        'pike/tui/',
        'pike/frontend/',
        'md4c.h',
        'utf8proc.h',
    ),
    'config': (
        'pike/ai/',
        'pike/tools/',
        'pike/session/',
        'pike/cli/',
        'pike/tui/',
        'pike/frontend/',
        'md4c.h',
        'utf8proc.h',
    ),
    'ai': (
        'pike/config/',
        'pike/tools/',
        'pike/session/',
        'pike/cli/',
        'pike/tui/',
        'pike/frontend/',
        'md4c.h',
        'utf8proc.h',
    ),
    'tools': (
        'pike/session/',
        'pike/cli/',
        'pike/tui/',
        'pike/frontend/',
        'md4c.h',
        'utf8proc.h',
    ),
    'session': (
        'pike/cli/',
        'pike/tui/',
        'pike/frontend/',
        'md4c.h',
        'utf8proc.h',
    ),
}

FRONTEND_ALLOWED_SESSION_HEADERS = frozenset({
    'pike/session/CompactionConfig.hpp',
    'pike/session/ConversationRecord.hpp',
    'pike/session/PromptQueue.hpp',
    'pike/session/ReadModel.hpp',
    'pike/session/RunOutcome.hpp',
    'pike/session/SessionCommand.hpp',
    'pike/session/SessionCoordinator.hpp',
    'pike/session/SessionDirectory.hpp',
})

FRONTEND_SUBLAYER_FORBIDDEN_PREFIXES = {
    'frontend_cli': ('pike/tui/', 'md4c.h', 'utf8proc.h'),
    'frontend_tui': ('pike/cli/',),
}

# Target mapping between CMakeLists.txt and docs/module-dependencies.md.
IGNORED_CMAKE_TARGETS = frozenset({
    'pike_compile_options',
    'pike_tests',
    'pike_fake_mcp_server',
    'pike_fake_mcp_http_server',
})
IGNORED_LINK_ITEMS = frozenset({'pike_compile_options'})
CMAKE_TO_DOC_DEP = {
    'absl::inlined_vector': 'Abseil (inlined_vector)',
    'CURL::libcurl': 'libcurl',
    'glaze::glaze': 'glaze',
    'qjs': 'quickjs',
}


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
        sub = parts[2]
        if sub in LAYER_FORBIDDEN_INCLUDE_PREFIXES:
            return sub
        if sub == 'cli':
            return 'frontend_cli'
        if sub == 'tui':
            return 'frontend_tui'
        if sub == 'frontend':
            return 'frontend'
    if len(parts) >= 2 and parts[0] == 'src':
        sub = parts[1]
        if sub in LAYER_FORBIDDEN_INCLUDE_PREFIXES:
            return sub
        if sub == 'frontend':
            if len(parts) >= 3 and parts[2] == 'cli':
                return 'frontend_cli'
            if len(parts) >= 3 and parts[2] == 'tui':
                return 'frontend_tui'
            return 'frontend'
        if sub == 'app':
            return 'frontend'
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
                f'(AGENTS.md rule 2; keep third-party headers in .cpp files or allowlist explicitly)'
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
            f'(AGENTS.md rule 4 / ADR-0004: pike_session knows nothing about terminal escape codes)'
        )
    return errors


def check_single_threaded(rel_path, source, *, _includes=None, _code_only=None):
    errors = []
    includes = iter_includes(source) if _includes is None else _includes
    for line_no, inc in includes:
        if inc in FORBIDDEN_THREAD_HEADERS:
            errors.append(
                f'{rel_path}:{line_no}: forbidden threading header <{inc}> '
                f'(AGENTS.md rule 3 / ADR-0001: all I/O runs on the single-threaded EventLoop)'
            )
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_THREAD_SYMBOLS.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden threading primitive "{m.group(0)}" '
            f'(AGENTS.md rule 3 / ADR-0001: single-threaded runtime)'
        )
    return errors


def check_source_layering(rel_path, source, *, _includes=None):
    errors = []
    layer = classify_layer(rel_path)
    if layer is None:
        return errors
    includes = iter_includes(source) if _includes is None else _includes
    if layer in ('frontend', 'frontend_cli', 'frontend_tui'):
        forbidden_sub = FRONTEND_SUBLAYER_FORBIDDEN_PREFIXES.get(layer, ())
        for line_no, inc in includes:
            if inc.startswith('pike/session/') and inc not in FRONTEND_ALLOWED_SESSION_HEADERS:
                errors.append(
                    f'{rel_path}:{line_no}: frontend must not include session-internal header "{inc}" '
                    f'(AGENTS.md rule 4 / ADR-0004; see docs/module-dependencies.md)'
                )
            for prefix in forbidden_sub:
                if inc.startswith(prefix):
                    errors.append(
                        f'{rel_path}:{line_no}: layer {layer} must not include "{inc}" '
                        f'(AGENTS.md rule 4; see docs/module-dependencies.md)'
                    )
                    break
        return errors

    forbidden_prefixes = LAYER_FORBIDDEN_INCLUDE_PREFIXES[layer]
    for line_no, inc in includes:
        for prefix in forbidden_prefixes:
            if inc.startswith(prefix):
                errors.append(
                    f'{rel_path}:{line_no}: layer pike_{layer} must not include "{inc}" '
                    f'(AGENTS.md rule 4; see docs/module-dependencies.md)'
                )
                break
    return errors


FORBIDDEN_RUN_UNTIL_RE = re.compile(r'\bRunUntil\b')
RUN_UNTIL_EXEMPT_PATHS = frozenset({
    'src/tools/CodemodeSandbox.cpp',
    'src/support/EventLoop.cpp',
    'include/pike/support/EventLoop.hpp',
    'src/support/HttpClient.cpp',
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
            f'(ADR-0012; RunUntil is confined to CodemodeSandbox.cpp and outer/test boundaries)'
        )
    return errors


FORBIDDEN_BLOCKING_PROCESS_RE = re.compile(
    r'\b(?:fork|vfork|waitpid|waitid|popen|system)\s*\('
)
# Only ProcDriver (reactor-owned child spawning) and TuiApp (Ctrl+G interactive
# external editor while RawTerminal is suspended) may invoke fork/waitpid.
BLOCKING_PROCESS_EXEMPT_PATHS = frozenset({
    'src/support/ProcDriver.cpp',
    'src/frontend/tui/TuiApp.cpp',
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

MAX_IMPL_FILE_LINES = 2000

FORBIDDEN_C_ASSERT_HEADERS = frozenset({'cassert', 'assert.h'})
FORBIDDEN_C_ASSERT_RE = re.compile(r'(?<![.\w>])assert\s*\(')

_CLI_LONG_FLAG_RE = re.compile(r'(?<![a-zA-Z0-9_-])--[a-z][a-z0-9-]*')
_CLI_REGISTERED_FLAG_RE = re.compile(
    r'\bAdd(?:Flag|FlagCallback|Option|MultiOption|OptionalOption)\s*\(\s*"(--[a-z][a-z0-9-]*)"'
)
_CLI_COMPARED_FLAG_RE = re.compile(r'==\s*"(--[a-z][a-z0-9-]*)"')
TOP_LEVEL_CLI_PATHS = frozenset({
    'src/app/main.cpp',
    'src/frontend/cli/CliApp.cpp',
})

_TEST_CASE_RE = re.compile(
    r'\bTEST_CASE\s*\(((?:\s*"(?:\\.|[^"\\])*")+)\s*\)'
)
_STRING_PART_RE = re.compile(r'"((?:\\.|[^"\\])*)"')


def _count_call_args(source, open_paren_index):
    """Count top-level comma-separated arguments starting at '(' or return None if unbalanced."""
    depth_paren = 1
    depth_brace = 0
    depth_bracket = 0
    has_token = False
    commas = 0
    i = open_paren_index + 1
    n = len(source)
    while i < n:
        ch = source[i]
        if ch == '(':
            depth_paren += 1
            has_token = True
        elif ch == ')':
            depth_paren -= 1
            if depth_paren == 0:
                return (commas + 1) if has_token else 0
        elif ch == '{':
            depth_brace += 1
            has_token = True
        elif ch == '}':
            depth_brace = max(0, depth_brace - 1)
        elif ch == '[':
            depth_bracket += 1
            has_token = True
        elif ch == ']':
            depth_bracket = max(0, depth_bracket - 1)
        elif ch == ',' and depth_paren == 1 and depth_brace == 0 and depth_bracket == 0:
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
            f'(AGENTS.md rule 3 / ADR-0001: all subprocess I/O runs on the single-threaded EventLoop)'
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
            f'(AGENTS.md rule 3 / ADR-0001: all waits run on the single-threaded EventLoop)'
        )
    return errors


def check_no_throwing_stdlib(rel_path, source, *, _includes=None, _code_only=None):
    errors = []
    includes = iter_includes(source) if _includes is None else _includes
    for line_no, inc in includes:
        if inc == 'regex':
            errors.append(
                f'{rel_path}:{line_no}: forbidden throwing header <regex> under -fno-exceptions '
                f'(AGENTS.md rule 1: throwing stdlib APIs abort under -fno-exceptions)'
            )
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    for m in FORBIDDEN_THROWING_STDLIB_RE.finditer(code_only):
        line_no = code_only.count('\n', 0, m.start()) + 1
        errors.append(
            f'{rel_path}:{line_no}: forbidden throwing stdlib symbol "{m.group(0)}" under -fno-exceptions '
            f'(AGENTS.md rule 1: use std::from_chars or explicit parsing instead)'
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
                f'(AGENTS.md rule 1: pass std::error_code so filesystem errors do not abort under -fno-exceptions)'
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


def check_max_file_lines(rel_path, source, max_lines=MAX_IMPL_FILE_LINES):
    """Enforce the implementation-file line-count ceiling on src/**/*.cpp."""
    p = pathlib.PurePosixPath(rel_path)
    if not (p.parts and p.parts[0] == 'src' and p.suffix == '.cpp'):
        return []
    line_count = len(source.splitlines())
    if line_count > max_lines:
        return [
            f'{rel_path}: {line_count} lines exceeds maximum allowed {max_lines} lines '
            f'for implementation files (split cohesive helpers into dedicated translation units)'
        ]
    return []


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


def parse_readme_cli_flags(readme_text):
    """Parse long CLI flags from the Markdown table under '## CLI reference' in README.md.

    Returns a dict mapping flag -> line_no, or None if the section/table is missing.
    """
    lines = readme_text.splitlines()
    section_start = None
    for idx, line in enumerate(lines):
        if line.strip() == '## CLI reference':
            section_start = idx + 1
            break
    if section_start is None:
        return None

    in_table = False
    found_header = False
    flags = {}
    for idx in range(section_start, len(lines)):
        stripped = lines[idx].strip()
        if stripped.startswith('## '):
            break
        if not stripped.startswith('|'):
            if in_table:
                break
            continue
        cells = [c.strip() for c in stripped.strip('|').split('|')]
        if len(cells) < 2:
            continue
        if not found_header:
            in_table = True
            found_header = True
            continue
        if all(set(c) <= {'-', ':', ' '} for c in cells):
            continue
        for flag in _CLI_LONG_FLAG_RE.findall(cells[0]):
            flags.setdefault(flag, idx + 1)

    if not in_table:
        return None
    return flags


def check_readme_cli_flags(readme_text, cli_sources):
    """Ensure README.md's '## CLI reference' table stays in sync with CLI parsing code."""
    errors = []
    documented = parse_readme_cli_flags(readme_text)
    if documented is None:
        return ['README.md: missing "## CLI reference" Markdown table']

    top_level_implemented = set()
    all_implemented = set()
    for rel_path, source in cli_sources:
        cleaned = strip_comments(source)
        found = set(_CLI_REGISTERED_FLAG_RE.findall(cleaned))
        found.update(_CLI_COMPARED_FLAG_RE.findall(cleaned))
        all_implemented.update(found)
        if rel_path in TOP_LEVEL_CLI_PATHS:
            top_level_implemented.update(found)

    for flag in sorted(set(documented) - all_implemented):
        line_no = documented[flag]
        errors.append(
            f'README.md:{line_no}: documented CLI flag "{flag}" is not parsed in CLI sources '
            f'(remove stale flag from README.md or wire it in src/app/main.cpp)'
        )
    for flag in sorted(top_level_implemented - set(documented)):
        errors.append(
            f'README.md: top-level CLI flag "{flag}" is parsed in CLI sources '
            f'but missing from "## CLI reference" table'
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
    errors.extend(check_max_file_lines(rel_path, source))
    errors.extend(check_header_hygiene(rel_path, source, _includes=includes))
    errors.extend(check_single_threaded(rel_path, source, _includes=includes, _code_only=code_only))
    errors.extend(check_no_blocking_process_calls(rel_path, source, _code_only=code_only))
    errors.extend(check_no_blocking_wait_calls(rel_path, source, _code_only=code_only))
    errors.extend(check_no_throwing_stdlib(rel_path, source, _includes=includes, _code_only=code_only))
    errors.extend(check_no_c_assert(rel_path, source, _includes=includes, _code_only=code_only))
    errors.extend(check_no_bare_nolint(rel_path, source))
    errors.extend(check_source_layering(rel_path, source, _includes=includes))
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


@dataclass(frozen=True)
class ModuleDeps:
    depends_on: frozenset
    private_third_party: frozenset


def _strip_cmake_comments(text):
    return '\n'.join(re.sub(r'#.*', '', line) for line in text.splitlines())


def parse_cmake_modules(cmake_text):
    """Parse add_library/add_executable and target_link_libraries from CMakeLists.txt."""
    cleaned = _strip_cmake_comments(cmake_text)
    target_kinds = {}
    for m in re.finditer(r'\b(add_library|add_executable)\s*\(\s*([A-Za-z0-9_.-]+)', cleaned):
        kind, name = m.group(1), m.group(2)
        if name not in IGNORED_CMAKE_TARGETS:
            target_kinds[name] = kind

    modules = {name: (set(), set()) for name in target_kinds}
    for m in re.finditer(r'\btarget_link_libraries\s*\(([^)]*)\)', cleaned, re.DOTALL):
        tokens = m.group(1).split()
        if not tokens:
            continue
        target = tokens[0]
        if target not in modules:
            continue
        kind = target_kinds[target]
        scope = None
        pub_set, priv_set = modules[target]
        for tok in tokens[1:]:
            if tok in ('PUBLIC', 'PRIVATE', 'INTERFACE'):
                scope = tok
                continue
            if tok in IGNORED_LINK_ITEMS or tok.startswith('$'):
                continue
            mapped = CMAKE_TO_DOC_DEP.get(tok, tok)
            if kind == 'add_executable':
                # Executables have no PUBLIC consumers; their links are listed in "Depends on".
                pub_set.add(mapped)
            elif scope == 'PRIVATE':
                priv_set.add(mapped)
            else:
                pub_set.add(mapped)

    return {
        name: ModuleDeps(frozenset(pub), frozenset(priv))
        for name, (pub, priv) in modules.items()
    }


def _parse_doc_dep_cell(cell):
    text = cell.strip()
    if text in ('', '—', '-', 'none', 'None'):
        return frozenset()
    items = set()
    # Split on commas outside parentheses so notes like "(a pure rasterizer, [ADR])" stay attached.
    parts = []
    depth = 0
    current = []
    for ch in text:
        if ch == '(':
            depth += 1
            current.append(ch)
        elif ch == ')':
            depth = max(0, depth - 1)
            current.append(ch)
        elif ch == ',' and depth == 0:
            parts.append(''.join(current))
            current = []
        else:
            current.append(ch)
    if current:
        parts.append(''.join(current))

    for part in parts:
        item = part.strip().replace('`', '')
        if not item:
            continue
        # Keep "Abseil (inlined_vector)" intact; strip explanatory parenthetical notes on others.
        if item != 'Abseil (inlined_vector)':
            item = item.split('(', 1)[0].strip()
        if item:
            items.add(item)
    return frozenset(items)


def parse_doc_module_table(doc_text):
    """Parse the Markdown dependency table in docs/module-dependencies.md."""
    modules = {}
    in_table = False
    for line in doc_text.splitlines():
        stripped = line.strip()
        if not stripped.startswith('|'):
            if in_table:
                break
            continue
        cells = [c.strip() for c in stripped.strip('|').split('|')]
        if len(cells) < 3:
            continue
        if cells[0] == 'Module':
            in_table = True
            continue
        if all(set(c) <= {'-', ':'} for c in cells):
            continue
        if not in_table:
            continue
        mod_match = re.search(r'`([^`]+)`', cells[0])
        mod_name = mod_match.group(1) if mod_match else cells[0].strip()
        modules[mod_name] = ModuleDeps(
            depends_on=_parse_doc_dep_cell(cells[1]),
            private_third_party=_parse_doc_dep_cell(cells[2]),
        )
    return modules


def check_module_dependency_table(cmake_text, doc_text):
    errors = []
    cmake_mods = parse_cmake_modules(cmake_text)
    doc_mods = parse_doc_module_table(doc_text)

    for mod in sorted(set(cmake_mods) - set(doc_mods)):
        errors.append(
            f'docs/module-dependencies.md: missing module `{mod}` present in CMakeLists.txt'
        )
    for mod in sorted(set(doc_mods) - set(cmake_mods)):
        errors.append(
            f'docs/module-dependencies.md: lists module `{mod}` not found in CMakeLists.txt'
        )
    for mod in sorted(set(cmake_mods) & set(doc_mods)):
        cm = cmake_mods[mod]
        dm = doc_mods[mod]
        if cm.depends_on != dm.depends_on:
            errors.append(
                f'docs/module-dependencies.md: `{mod}` Depends on mismatch '
                f'(CMakeLists.txt={sorted(cm.depends_on)}, doc={sorted(dm.depends_on)})'
            )
        if cm.private_third_party != dm.private_third_party:
            errors.append(
                f'docs/module-dependencies.md: `{mod}` Third-party kept private mismatch '
                f'(CMakeLists.txt={sorted(cm.private_third_party)}, doc={sorted(dm.private_third_party)})'
            )
    return errors


def main():
    errors = []
    source_paths = sorted(
        p for directory in ('include', 'src')
        for p in (ROOT / directory).rglob('*')
        if p.suffix in ('.cpp', '.hpp')
    )
    cli_sources = []
    for path in source_paths:
        rel_path = path.relative_to(ROOT).as_posix()
        try:
            content = path.read_text(encoding='utf-8')
        except (OSError, UnicodeError) as exc:
            errors.append(f'{rel_path}: {exc}')
            continue
        errors.extend(check_source_file(rel_path, content))
        if rel_path == 'src/app/main.cpp' or (
            rel_path.startswith('src/frontend/cli/') and rel_path.endswith('.cpp')
        ):
            cli_sources.append((rel_path, content))

    cmake_path = ROOT / 'CMakeLists.txt'
    doc_path = ROOT / 'docs' / 'module-dependencies.md'
    errors.extend(
        check_module_dependency_table(
            cmake_path.read_text(encoding='utf-8'),
            doc_path.read_text(encoding='utf-8'),
        )
    )

    markdown_paths = [
        p for p in (ROOT / 'AGENTS.md', ROOT / 'README.md', ROOT / 'GLOSSARY.md')
        if p.exists()
    ] + sorted((ROOT / 'docs').rglob('*.md'))
    readme_text = None
    for md_path in markdown_paths:
        rel_md = md_path.relative_to(ROOT).as_posix()
        try:
            md_text = md_path.read_text(encoding='utf-8')
        except (OSError, UnicodeError) as exc:
            errors.append(f'{rel_md}: {exc}')
            continue
        if rel_md == 'README.md':
            readme_text = md_text
        errors.extend(check_markdown_links(rel_md, md_text, ROOT))

    if readme_text is not None:
        errors.extend(check_readme_cli_flags(readme_text, cli_sources))

    test_paths = sorted(
        p for p in (ROOT / 'tests').rglob('*.cpp')
    ) if (ROOT / 'tests').exists() else []
    test_sources = []
    for test_path in test_paths:
        rel_test = test_path.relative_to(ROOT).as_posix()
        try:
            test_sources.append((rel_test, test_path.read_text(encoding='utf-8')))
        except (OSError, UnicodeError) as exc:
            errors.append(f'{rel_test}: {exc}')
    errors.extend(check_duplicate_test_cases(test_sources))

    if errors:
        for err in errors:
            print(err, file=sys.stderr)
        return 1
    print(
        f'PASS: architecture rules ({len(source_paths)} source files + '
        f'{len(test_sources)} test files + '
        f'module dependency table + {len(markdown_paths)} markdown docs)'
    )
    return 0


if __name__ == '__main__':
    sys.exit(main())
