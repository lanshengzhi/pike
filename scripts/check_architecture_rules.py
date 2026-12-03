#!/usr/bin/env python3
"""Enforce Pike's mechanical architecture rules from AGENTS.md."""
import pathlib
import re
import sys
from dataclasses import dataclass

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
ALLOWED_PUBLIC_THIRD_PARTY_HEADERS = frozenset()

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
    'json': frozenset(),
    'support': frozenset({'support'}),
    'config': frozenset({'support', 'config'}),
    'ai': frozenset({'support', 'config', 'ai'}),
    'tools': frozenset({'support', 'config', 'ai', 'tools'}),
    'session': frozenset({'support', 'config', 'ai', 'tools', 'session'}),
    'frontend': frozenset({'support', 'config', 'ai', 'tools', 'session', 'frontend'}),
    'cli': frozenset({'support', 'config', 'ai', 'tools', 'session', 'frontend', 'cli'}),
    'tui': frozenset({'support', 'config', 'ai', 'tools', 'session', 'frontend', 'tui'}),
    'app': frozenset({'support', 'config', 'ai', 'tools', 'session', 'frontend', 'cli', 'tui'}),
}

# Sublayers that a layer links strictly PRIVATE and therefore must never appear
# in that layer's public headers (`include/pike/<layer>/**`).
PUBLIC_HEADER_FORBIDDEN_PIKE_SUBDIRS = {
    'ai': frozenset({'config'}),
}

TUI_ONLY_THIRD_PARTY_HEADERS = frozenset({'md4c.h', 'utf8proc.h'})

VERSION_SSOT_HEADER = 'include/pike/support/Version.hpp'
JSON_WRITE_SSOT_HEADER = 'src/json/pike_json/JsonWrite.hpp'
JSON_WRITE_SSOT_INCLUDE = 'pike_json/JsonWrite.hpp'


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
    allowed_desc = ', '.join(sorted(allowed_subdirs)) or 'none'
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
            elif (
                rel_path.startswith(f'include/pike/{layer}/')
                and target_sub in PUBLIC_HEADER_FORBIDDEN_PIKE_SUBDIRS.get(layer, frozenset())
            ):
                errors.append(
                    f'{rel_path}:{line_no}: public header in {layer_label} must not include "{inc}" '
                    f'({layer_label} links pike_{target_sub} strictly PRIVATE; keep pike/{target_sub}/ '
                    f'includes inside src/{layer}/)'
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
            and inc != JSON_WRITE_SSOT_INCLUDE
            and rel_dir is not None
            and rel_dir.is_dir()
            and not (rel_dir / inc).is_file()
        ):
            errors.append(
                f'{rel_path}:{line_no}: private header "{inc}" does not belong to {rel_dir.relative_to(repo_root).as_posix()} '
                f'(move the interface to include/pike/<layer>/ if shared across layers)'
            )
    return errors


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


ORPHAN_PUBLIC_HEADER_ALLOWLIST = frozenset({
    'include/pike/support/Overloaded.hpp',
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


def check_assert_headers(rel_path, includes):
    errors = []
    for line_no, inc in includes:
        if inc in FORBIDDEN_C_ASSERT_HEADERS:
            errors.append(
                f'{rel_path}:{line_no}: forbidden C assert header <{inc}> '
                f'(High-SNR Diagnostics / -fno-exceptions: return pike::Fail / pike::Status instead of assert)'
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


def check_no_orphan_private_headers(source_entries):
    """Ensure every private header under src/ is included by at least one production file."""
    private_headers = set()
    included_private_headers = set()
    for rel_path, source in source_entries:
        p = pathlib.PurePosixPath(rel_path)
        if p.parts and p.parts[0] == 'src' and p.suffix == '.hpp':
            private_headers.add(rel_path)
        if not (p.parts and p.parts[0] == 'src'):
            continue
        rel_dir = p.parent
        for _, inc in iter_includes(source):
            if not (inc.endswith('.hpp') or inc.endswith('.h')) or inc.startswith('pike/'):
                continue
            candidate = (rel_dir / inc).as_posix()
            if candidate != rel_path:
                included_private_headers.add(candidate)
            src_candidate = (pathlib.PurePosixPath('src') / inc).as_posix()
            if src_candidate != rel_path:
                included_private_headers.add(src_candidate)
            if inc == JSON_WRITE_SSOT_INCLUDE and JSON_WRITE_SSOT_HEADER != rel_path:
                included_private_headers.add(JSON_WRITE_SSOT_HEADER)

    errors = []
    for hdr in sorted(private_headers):
        if hdr not in included_private_headers:
            errors.append(
                f'{hdr}: orphan private header with no production include under src/ '
                f'(remove dead code or include it from its owning module)'
            )
    return errors


_PUBLIC_CONFIG_STRUCT_RE = re.compile(r'\bstruct\s+([A-Za-z0-9_]*Config)\s*\{')
_CONFIG_FIELD_NAME_RE = re.compile(r'([A-Za-z_][A-Za-z0-9_]*)\s*$')
_CONFIG_NON_FIELD_PREFIXES = (
    'using ',
    'static ',
    'constexpr ',
    'enum ',
    'struct ',
    'class ',
    'friend ',
    'public:',
    'private:',
    'protected:',
    'template ',
    'template<',
)


def _extract_top_level_struct_fields(code, open_brace_end):
    """Extract top-level data member names from a C++ struct body."""
    pos = open_brace_end
    depth = 1
    body_chars = []
    while pos < len(code) and depth > 0:
        ch = code[pos]
        if ch == '{':
            depth += 1
        elif ch == '}':
            depth -= 1
        if depth == 1 and ch not in '{}':
            body_chars.append(ch)
        elif depth > 1:
            body_chars.append(' ')
        pos += 1
    fields = []
    for raw_stmt in ''.join(body_chars).split(';'):
        stmt = raw_stmt.strip()
        if not stmt or stmt.startswith(_CONFIG_NON_FIELD_PREFIXES):
            continue
        head = stmt.split('=', 1)[0].strip()
        if '(' in head:
            continue
        match = _CONFIG_FIELD_NAME_RE.search(head)
        if match:
            fields.append(match.group(1))
    return fields


def check_no_dead_public_config_fields(source_entries):
    """Ensure every field in a public *Config struct under include/pike/ is referenced in src/."""
    src_tokens = set()
    for rel_path, source in source_entries:
        p = pathlib.PurePosixPath(rel_path)
        if p.parts and p.parts[0] == 'src':
            src_tokens.update(
                re.findall(r'[A-Za-z_][A-Za-z0-9_]*', strip_comments_and_literals(source))
            )

    errors = []
    for rel_path, source in source_entries:
        p = pathlib.PurePosixPath(rel_path)
        if not (len(p.parts) >= 3 and p.parts[0] == 'include' and p.parts[1] == 'pike' and p.suffix == '.hpp'):
            continue
        code = strip_comments_and_literals(source)
        for match in _PUBLIC_CONFIG_STRUCT_RE.finditer(code):
            struct_name = match.group(1)
            line_no = code.count('\n', 0, match.start()) + 1
            for field in _extract_top_level_struct_fields(code, match.end()):
                if field not in src_tokens:
                    errors.append(
                        f'{rel_path}:{line_no}: public config field "{struct_name}::{field}" '
                        f'has no reference under src/ (remove dead public Config fields)'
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
    views = {'code': code_only, 'comments_removed': cleaned}
    errors.extend(check_regex_rules(rel_path, source, 'blocking_process', 'blocking_wait', views=views))
    errors.extend(check_no_throwing_stdlib(rel_path, source, _includes=includes, _code_only=code_only))
    errors.extend(check_assert_headers(rel_path, includes))
    errors.extend(check_regex_rules(
        rel_path, source, 'c_assert', 'capturing_coroutine_lambdas', 'raw_heap_management',
        'raw_fd_or_file_handles', 'ignored_permission_syscalls', 'ignored_io_setup',
        'unredacted_parse_errors', 'shared_bool_liveness_guard', views=views,
    ))
    errors.extend(check_unsafe_glaze_write(
        rel_path, source, _includes=includes, _code_only=code_only,
    ))
    errors.extend(check_no_bare_nolint(rel_path, source))
    errors.extend(check_source_layering(rel_path, source, _includes=includes))
    errors.extend(check_regex_rules(
        rel_path, source, 'version_macro_ssot', 'run_until', 'terminal_escapes', views=views,
    ))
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


@dataclass(frozen=True)
class RegexRule:
    pattern: re.Pattern
    diagnostic: str
    prefixes: tuple = ('',)
    exempt: tuple | frozenset = ()
    view: str = 'code'
    call: bool = False
    skip_deleted_member: bool = False


REGEX_RULES = {
    # ProcDriver owns child spawning. TuiApp owns the suspended external editor.
    'blocking_process': (
        RegexRule(
            re.compile(r'\b(?:fork|vfork|waitpid|waitid|popen|system)\s*\('),
            'forbidden blocking process call "{match}()" outside ProcDriver '
            '(ADR-0001: spawn subprocesses via ProcDriver on EventLoop)',
            exempt=('src/support/ProcDriver.cpp', 'src/tui/TuiApp.cpp',),
            call=True,
        ),
    ),
    'blocking_wait': (
        RegexRule(
            re.compile(
                r'(?<![.\w>])(?:sleep|usleep|nanosleep|select|pselect|poll|ppoll|epoll_wait|epoll_pwait)\s*\('
            ),
            'forbidden blocking wait call "{match}()" outside EventLoop '
            '(ADR-0001: suspend via EventLoop timers/fd watches and co_await)',
            exempt=('src/support/EventLoop.cpp',),
            call=True,
        ),
    ),
    'c_assert': (
        RegexRule(
            re.compile(r'(?<![.\w>])assert\s*\('),
            'forbidden bare assert() call '
            '(High-SNR Diagnostics / -fno-exceptions: assert() vanishes under -DNDEBUG or aborts '
            'without structured ErrorCode/frames; return pike::Fail instead)',
        ),
    ),
    # Coroutine closures can dangle after suspension (CP.51).
    'capturing_coroutine_lambdas': (
        RegexRule(
            re.compile(
                r'\[\s*[^\s\]]+[^\]]*\]\s*(?:\([^)]*\))?\s*(?:mutable\s+)?(?:noexcept\s+)?->\s*(?:pike\s*::\s*)?Task\b'
            ),
            'forbidden capturing lambda coroutine (C++ Core Guidelines CP.51: '
            'capturing lambda closures dangle across suspension; use a captureless [] lambda with '
            'explicit parameters or pass Task directly to StartTask)',
        ),
    ),
    'raw_heap_management': (
        RegexRule(
            re.compile(r'\bnew\b'),
            'forbidden raw "new" expression '
            '(use std::make_unique / std::make_shared / value semantics instead)',
        ),
        RegexRule(
            re.compile(r'\bdelete\b'),
            'forbidden raw "delete" expression '
            '(use RAII smart pointers instead of manual delete)',
            skip_deleted_member=True,
        ),
        RegexRule(
            re.compile(
                r'(?<![.\w>])(?:\(\s*)?(?:(?:std)?\s*::\s*)?(?:malloc|calloc|realloc|free)(?:\s*\))?\s*\('
            ),
            'forbidden C heap allocator "{match}()" '
            '(use std::vector / std::string / std::unique_ptr instead)',
            call=True,
        ),
    ),
    'raw_fd_or_file_handles': (
        RegexRule(
            re.compile(r'(?<![.\w>])(?:\(\s*)?(?:::\s*)?close(?:\s*\))?\s*\('),
            'forbidden raw close() call outside UniqueFd / ProcDriver '
            '(manage POSIX file descriptors with pike::UniqueFd)',
            exempt=('include/pike/support/UniqueFd.hpp', 'src/support/ProcDriver.cpp',),
        ),
        RegexRule(
            re.compile(r'(?<![.\w>])(?:\(\s*)?(?:(?:std)?\s*::\s*)?(?:fopen|fclose)(?:\s*\))?\s*\('),
            'forbidden raw "{match}()" call outside UniqueFd.hpp '
            '(manage FILE* streams with pike::OpenFile / pike::UniqueFile / pike::CloseFile)',
            exempt=('include/pike/support/UniqueFd.hpp',),
            call=True,
        ),
    ),
    'ignored_permission_syscalls': (
        RegexRule(
            re.compile(r'(?:\(\s*void\s*\)|static_cast\s*<\s*void\s*>\s*\()\s*(?:::\s*)?f?chmod\s*\('),
            'ignored chmod()/fchmod() return value '
            '(ADR-0005: check the return code and fail closed with errno)',
        ),
    ),
    'ignored_io_setup': (
        RegexRule(
            re.compile(
                r'(?:\(\s*void\s*\)|static_cast\s*<\s*void\s*>\s*\()\s*(?:[A-Za-z_]\w*(?:\.|->))?RegisterFd\s*\('
            ),
            'ignored RegisterFd() return value '
            '(ADR-0001 / ADR-0005: check the Status and fail closed so queued I/O is never stranded)',
        ),
        RegexRule(
            re.compile(
                r'(?:\(\s*void\s*\)|static_cast\s*<\s*void\s*>\s*\()\s*(?:::\s*)?fcntl\s*\([^;\n]*\bF_SETFL\b'
            ),
            'ignored fcntl(..., F_SETFL, ...) return value '
            '(ADR-0001 / ADR-0005: verify O_NONBLOCK setup or fail closed with errno)',
            prefixes=('src/cli/', 'src/frontend/', 'src/support/', 'src/tui/',),
        ),
    ),
    'unredacted_parse_errors': (
        RegexRule(
            re.compile(r'\bglz\s*::\s*format_error\s*\('),
            'forbidden glz::format_error() in external wire/CLI boundary '
            '(ADR-0005: emit a redacted diagnostic without echoing raw input bytes)',
            prefixes=('src/cli/', 'src/frontend/',),
        ),
    ),
    'unsafe_glaze_write': (
        RegexRule(
            re.compile(r'\bglz\s*::\s*write(?:_[A-Za-z0-9_]+)?\b'),
            f'direct "{{match}}" outside {JSON_WRITE_SSOT_HEADER} '
            f'(use pike::json::Write / WriteOrEmpty from "{JSON_WRITE_SSOT_INCLUDE}" '
            f'so ASCII control characters 0x00-0x1F are always RFC-8259 escaped)',
            prefixes=('src/',),
            exempt=(JSON_WRITE_SSOT_HEADER,),
        ),
        RegexRule(
            re.compile(r'\bglz\s*::\s*to\s*<\s*(?:glz\s*::\s*)?JSON\b'),
            f'direct "{{match}}" outside {JSON_WRITE_SSOT_HEADER} '
            f'(use pike::json::Write / WriteOrEmpty from "{JSON_WRITE_SSOT_INCLUDE}" '
            f'so ASCII control characters 0x00-0x1F are always RFC-8259 escaped)',
            prefixes=('src/',),
            exempt=(JSON_WRITE_SSOT_HEADER,),
        ),
    ),
    'shared_bool_liveness_guard': (
        RegexRule(
            re.compile(r'\b(?:std\s*::\s*)?shared_ptr\s*<\s*bool\s*>\s+[A-Za-z_]*alive\w*\b'),
            'forbidden shared_ptr<bool> liveness token "{match}" '
            '(use pike::LifetimeOwner<T> and pike::WeakHandle<T> from pike/support/LifetimeGuard.hpp)',
        ),
    ),
    'version_macro_ssot': (
        RegexRule(
            re.compile(r'\bPIKE_VERSION_STRING\b'),
            f'direct PIKE_VERSION_STRING usage outside {VERSION_SSOT_HEADER} '
            '(include "pike/support/Version.hpp" and use pike::kVersion)',
            exempt=(VERSION_SSOT_HEADER,),
        ),
    ),
    'run_until': (
        RegexRule(
            re.compile(r'\bRunUntil\b'),
            'forbidden EventLoop::RunUntil call in core layer '
            '(ADR-0001: co_await pike::Task<T> instead; RunUntil is confined to outer CLI/test boundaries)',
            prefixes=tuple(f'{root}/{layer}/' for root in ('src', 'include/pike')
                           for layer in ('support', 'config', 'ai', 'session', 'tools')),
            exempt=('src/support/EventLoop.cpp', 'include/pike/support/EventLoop.hpp',),
        ),
    ),
    'terminal_escapes': (
        RegexRule(
            re.compile(r'\\x1[bB]|\\033|\\u001[bB]|\\e[\[\]()78]|\x1b'),
            'forbidden terminal escape sequence "{match}" in Headless Core '
            '(AGENTS.md: Strict Layering / ADR-0002: pike_session knows nothing about terminal escape codes)',
            prefixes=('src/session/', 'include/pike/session/',),
            view='comments_removed',
        ),
    ),
    'legacy_debt_tokens': (
        RegexRule(
            re.compile(
                r'\b(?:'
                r'ftxui'
                r'|magpie\w*'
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
            ),
            'forbidden historical debt token "{match}" '
            '(AGENTS.md: SSOT & snake_case Contracts / ADR-0005: keep codebase free of legacy compatibility traces)',
            view='raw',
        ),
    ),
}


def check_regex_rules(rel_path, source, *groups, views=None):
    scans = {'raw': source, **(views or {})}
    cleaners = {'code': strip_comments_and_literals, 'comments_removed': strip_comments}
    errors = []
    for group in groups:
        for rule in REGEX_RULES[group]:
            if not rel_path.startswith(rule.prefixes) or rel_path in rule.exempt:
                continue
            if rule.view not in scans:
                scans[rule.view] = cleaners[rule.view](source)
            text = scans[rule.view]
            for match in rule.pattern.finditer(text):
                if rule.skip_deleted_member and text[:match.start()].rstrip().endswith('='):
                    continue
                token = match.group().rstrip('(').strip() if rule.call else match.group()
                line = text.count('\n', 0, match.start()) + 1
                errors.append(f'{rel_path}:{line}: {rule.diagnostic.format(match=token)}')
    return errors


_GLAZE_GENERIC_DUMP_RE = re.compile(r'(?:->|\.)\s*dump\s*\(\s*\)')


def check_unsafe_glaze_write(rel_path, source, *, _includes=None, _code_only=None):
    """Ban unescaped Glaze JSON serialization in src/ outside JsonWrite.hpp."""
    if not rel_path.startswith('src/') or rel_path == JSON_WRITE_SSOT_HEADER:
        return []
    code_only = strip_comments_and_literals(source) if _code_only is None else _code_only
    errors = check_regex_rules(
        rel_path, source, 'unsafe_glaze_write', views={'code': code_only},
    )
    includes = list(iter_includes(source)) if _includes is None else _includes
    uses_glaze = (
        any(inc.startswith('glaze/') or inc == JSON_WRITE_SSOT_INCLUDE for _, inc in includes)
        or 'glz::generic' in code_only
    )
    if uses_glaze:
        for match in _GLAZE_GENERIC_DUMP_RE.finditer(code_only):
            line = code_only.count('\n', 0, match.start()) + 1
            errors.append(
                f'{rel_path}:{line}: direct Glaze .dump() outside {JSON_WRITE_SSOT_HEADER} '
                f'(glz::generic::dump() omits escape_control_characters; use pike::json::Write '
                f'from "{JSON_WRITE_SSOT_INCLUDE}" instead)'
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

    # app is the executable entry point; json is an internal header-only INTERFACE
    # wrapper with no public include/pike/json/ layer and no pike/* dependencies.
    expected_layers = {
        layer: frozenset(allowed - {layer})
        for layer, allowed in LAYER_ALLOWED_PIKE_SUBDIRS.items()
        if layer not in ('app', 'json')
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


def check_no_private_test_includes(rel_path, content):
    """Forbid tests/ from including private headers under src/ (ADR-0011)."""
    errors = []
    stripped = strip_comments(content)
    for match in _INCLUDE_RE.finditer(stripped):
        inc = match.group(1)
        parts = pathlib.PurePosixPath(inc).parts
        if 'src' in parts:
            line = stripped.count('\n', 0, match.start()) + 1
            errors.append(
                f'{rel_path}:{line}: tests/ must not include private src/ header '
                f'"{inc}" (ADR-0011: test through public include/pike/ seams only)'
            )
    return errors


def check_cmake_no_test_src_includes(rel_path, content):
    """Forbid pike_tests from adding any src/ include directory (ADR-0011)."""
    errors = []
    pattern = re.compile(
        r'target_include_directories\s*\(\s*pike_tests\b([^)]*)\)', re.DOTALL
    )
    for match in pattern.finditer(content):
        block = match.group(1)
        for line_offset, raw_line in enumerate(block.splitlines()):
            code_line = raw_line.split('#', 1)[0]
            if re.search(r'(?:^|[/\s])src(?:/|\s|$)', code_line):
                line = content.count('\n', 0, match.start(1)) + 1 + line_offset
                errors.append(
                    f'{rel_path}:{line}: pike_tests must not add src/ include '
                    f'directories (ADR-0011: zero private test includes)'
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
        errors.extend(check_regex_rules(rel_path, content, 'legacy_debt_tokens'))
    errors.extend(check_no_orphan_public_headers(source_entries))
    errors.extend(check_no_orphan_private_headers(source_entries))
    errors.extend(check_no_dead_public_config_fields(source_entries))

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
        errors.extend(check_regex_rules(rel_md, md_text, 'legacy_debt_tokens'))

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
            errors.extend(check_regex_rules(
                rel_test, test_text, 'capturing_coroutine_lambdas', 'version_macro_ssot',
            ))
            errors.extend(check_no_private_test_includes(rel_test, test_text))
            errors.extend(check_adr_references(rel_test, test_text, valid_adr_ids))
            errors.extend(check_regex_rules(rel_test, test_text, 'legacy_debt_tokens'))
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
        errors.extend(check_regex_rules(rel_extra, extra_text, 'legacy_debt_tokens'))
        if rel_extra == 'CMakeLists.txt':
            errors.extend(check_cmake_no_test_src_includes(rel_extra, extra_text))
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
