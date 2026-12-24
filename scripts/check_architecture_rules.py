#!/usr/bin/env python3
"""Enforce Pike's mechanical architecture rules."""
from dataclasses import dataclass
import pathlib
import re
import sys

from _common import (
    ROOT,
    _CPP_COMMENT,
    _preserve_newlines,
    collect_files,
    iter_includes,
    strip_comments,
    strip_comments_and_literals,
)

# Public headers under include/ may only include pike/ headers, C++ stdlib headers
# (no '.' or '/'), POSIX/C system headers below, or explicitly allowlisted headers.
ALLOWED_PUBLIC_THIRD_PARTY_HEADERS = frozenset()
ALLOWED_PUBLIC_SYSTEM_HEADERS = frozenset(
    'arpa/inet.h ctype.h dirent.h errno.h fcntl.h inttypes.h limits.h netinet/in.h '
    'poll.h pthread.h signal.h stdarg.h stdbool.h stddef.h stdint.h stdio.h stdlib.h '
    'string.h sys/epoll.h sys/eventfd.h sys/ioctl.h sys/socket.h sys/stat.h sys/types.h '
    'sys/wait.h termios.h time.h unistd.h'.split()
)

FORBIDDEN_THREAD_HEADERS = frozenset(
    'thread mutex shared_mutex condition_variable future latch barrier semaphore stop_token'.split()
)
OFFLOAD_POOL_IMPL_PATH = 'src/support/OffloadPool.cpp'
OFFLOAD_POOL_ALLOWED_THREAD_HEADERS = frozenset({'thread', 'mutex', 'condition_variable'})

# Canonical acyclic module dependency DAG (transitive closure of allowed
# include/pike/<subdir>/ dependencies per layer).
_CORE_CHAIN = ('support', 'config', 'ai', 'tools', 'session', 'frontend')
LAYER_ALLOWED_PIKE_SUBDIRS = {
    **{layer: frozenset(_CORE_CHAIN[:i + 1]) for i, layer in enumerate(_CORE_CHAIN)},
    'agents': frozenset((*_CORE_CHAIN, 'agents')),
    'cli': frozenset((*_CORE_CHAIN, 'agents', 'cli')),
    'tui': frozenset((*_CORE_CHAIN, 'tui')),
    'app': frozenset((*_CORE_CHAIN, 'agents', 'cli', 'tui')),
}
PUBLIC_HEADER_FORBIDDEN_PIKE_SUBDIRS = {'ai': frozenset({'config'})}
TUI_ONLY_THIRD_PARTY_HEADERS = frozenset({'md4c.h', 'utf8proc.h'})
TOOLS_ONLY_THIRD_PARTY_HEADERS = frozenset({'quickjs.h'})
ORPHAN_PUBLIC_HEADER_ALLOWLIST = frozenset({'include/pike/support/Overloaded.hpp'})
PUBLIC_VIEW_LIFETIMEBOUND_ALLOWLIST = frozenset({
    ('include/pike/ai/ModelRuntime.hpp', 'RecordedRequests'),
    ('include/pike/support/Json.hpp', 'Key'),
})
VERSION_SSOT_HEADER = 'include/pike/support/Version.hpp'

# Hotspot ratchet. No source or test file may exceed MAX_FILE_LINES. The files
# below were already larger when the rule landed: each is frozen at its size
# rounded up to the next 100 lines and may only shrink. When one does, lower its
# entry (or drop it once the file is within the limit). Never raise an entry or
# add one — move a responsibility into its own file instead.
MAX_FILE_LINES = 2000
FILE_LINE_BUDGETS = {
    'src/ai/ModelRuntime.cpp': 2900,
    'src/ai/ProtocolAdapters.cpp': 4000,
    'src/cli/DaemonCommand.cpp': 4200,
    'src/cli/HostProtocol.cpp': 3800,
    'src/session/ContextPipeline.cpp': 3100,
    'src/session/SessionCodec.cpp': 2300,
    'src/session/SessionCoordinator.cpp': 4100,
    'src/session/SessionStore.cpp': 2500,
    'src/tools/BashSpill.cpp': 2100,
    'src/tools/BuiltinFileTools.cpp': 2300,
    'src/tools/BuiltinSearchTools.cpp': 2400,
    'src/tools/CodemodeExecutor.cpp': 2200,
    'src/tools/McpHost.cpp': 2600,
    'src/tools/ReadText.cpp': 2600,
    'src/tui/OverlayEngine.cpp': 3200,
    'src/tui/ToolRenderers.cpp': 2300,
    'src/tui/TuiCommands.cpp': 2300,
    'src/tui/TuiController.cpp': 3400,
    'tests/ai/ModelRuntimeTest.cpp': 3800,
    'tests/session/SessionCoordinatorTest.cpp': 2200,
    'tests/tools/CodemodeTest.cpp': 2900,
    'tests/tools/McpHostTest.cpp': 2900,
    'tests/tools/ToolPipelineTest.cpp': 2200,
    'tests/tui/TuiSessionTest.cpp': 4000,
}

# Environment ratchet. Headless Core gets its settings from pike_config or from
# values its caller passes in; frontends and pike_config are where the process
# environment is read. The reads below predate the rule: the count per file may
# only go down (lower or drop the entry when it does). Never raise an entry or
# add one.
ENV_READ_LAYERS = frozenset({'support', 'ai', 'tools', 'session'})
ENV_READ_BUDGETS = {
    'src/ai/ModelRuntime.cpp': 3,
    'src/ai/ModelTypes.cpp': 1,
    'src/ai/OAuthLogin.cpp': 1,
    'src/ai/ProtocolAdapters.cpp': 5,
    'src/session/SessionStore.cpp': 2,
    'src/support/HttpClient.cpp': 1,
    'src/support/PathUtils.cpp': 1,
    'src/tools/BashExecutor.cpp': 2,
    'src/tools/BuiltinSearchTools.cpp': 1,
    'src/tools/CodemodeWorker.cpp': 1,
    'src/tools/HookRunner.cpp': 1,
    'src/tools/McpConfig.cpp': 2,
    'src/tools/McpOAuth.cpp': 1,
}
_ENV_READ_RE = re.compile(r'(?<![.\w>])(?:(?:std)?\s*::\s*)?(?:secure_)?getenv\s*\(')
JSON_BACKEND_IMPL_PATH = 'src/support/Json.cpp'

_CORE_PREFIXES = tuple(
    f'{root}/{layer}/' for root in ('src', 'include/pike')
    for layer in ('support', 'config', 'ai', 'session', 'tools')
)
_PTHREAD_RE = r'\b(?:pthread_create|pthread_mutex_\w+|pthread_cond_\w+|pthread_rwlock_\w+|pthread_spin_\w+)\b'
_FS_CALL_RE = re.compile(r'\b(?:std\s*::\s*filesystem|fs)\s*::\s*([a-z_]+)\s*\(')
_FS_DIR_ITER_RE = re.compile(
    r'\b(?:std\s*::\s*filesystem|fs)\s*::\s*(recursive_directory_iterator|directory_iterator)'
    r'(?:\s+[A-Za-z_]\w*)?\s*([({])'
)
# Minimum argument counts for non-throwing (std::error_code&) std::filesystem overloads.
FS_MIN_NONTHROWING_ARGS = {
    **dict.fromkeys(('current_path', 'temp_directory_path'), 1),
    **dict.fromkeys((
        'exists', 'is_directory', 'is_regular_file', 'is_symlink', 'file_size',
        'create_directory', 'create_directories', 'remove', 'remove_all',
        'canonical', 'weakly_canonical', 'absolute', 'relative', 'proximate',
        'status', 'symlink_status', 'read_symlink', 'space', 'hard_link_count',
        'last_write_time',
    ), 2),
    **dict.fromkeys(('rename', 'equivalent', 'resize_file', 'copy', 'copy_file', 'permissions'), 3),
}

_MD_FENCE_RE = re.compile(r'^[ \t]*(`{3,}|~{3,})[^\n]*\n[\s\S]*?^[ \t]*\1[ \t]*$', re.MULTILINE)
_MD_INLINE_CODE_RE = re.compile(r'`[^`\n]+`')
_MD_LINK_RE = re.compile(r'\[[^\]]*\]\(([^)\n]+)\)')
_ADR_FILE_RE = re.compile(r'^(\d{4})-[a-z0-9-]+\.md$')
_ADR_STATUS_RE = re.compile(r'^[ \t]*-?[ \t]*Status:[ \t]*(\S+)', re.MULTILINE)
_ADR_REF_RE = re.compile(r'\bADR-(\d{4})\b')
_TEST_CASE_RE = re.compile(r'\bTEST_CASE\s*\(((?:\s*"(?:\\.|[^"\\])*")+)\s*\)')
_STRING_PART_RE = re.compile(r'"((?:\\.|[^"\\])*)"')
_PUBLIC_CONFIG_STRUCT_RE = re.compile(r'\bstruct\s+([A-Za-z0-9_]*Config)\s*\{')
_CONFIG_FIELD_NAME_RE = re.compile(r'([A-Za-z_][A-Za-z0-9_]*)\s*$')
_CONFIG_NON_FIELD_PREFIXES = (
    'using ', 'static ', 'constexpr ', 'enum ', 'struct ', 'class ',
    'friend ', 'public:', 'private:', 'protected:', 'template ', 'template<',
)
_CMAKE_COMMENT_RE = re.compile(r'#[^\n]*')
_CMAKE_ALLOWED_LAYER_RE = re.compile(r'^\s*set\(\s*_allowed_pike_([a-z_]+)\s+([^)]*)\)', re.MULTILINE)
_CMAKE_TEST_INC_RE = re.compile(r'target_include_directories\s*\(\s*(?:pike_tests|pike_bench)\b([^)]*)\)', re.DOTALL)
_PUBLIC_VIEW_METHOD_RE = re.compile(
    r'^[ \t]+(?:\[\[nodiscard\]\]\s+)?(?:virtual\s+)?(?:inline\s+)?(?:constexpr\s+)?'
    r'std::(?:string_view|span<[^>]+>)\s+([A-Za-z_]\w*)\s*\([^;{}]*\)\s*[^;{}]*[;{]',
    re.MULTILINE,
)
_NS_ALIAS_RE = re.compile(r'\bnamespace\s+([A-Za-z_]\w*)\s*=\s*([A-Za-z_]\w*(?:\s*::\s*[A-Za-z_]\w*)*)\s*;')
_JSON_CODEC_SPEC_RE = re.compile(r'\btemplate\s*<\s*>\s*struct\s+(JsonStruct|JsonValueCodec)\s*<')


def _is_disallowed_public_include(inc):
    return not (
        inc.startswith('pike/')
        or inc in ALLOWED_PUBLIC_THIRD_PARTY_HEADERS
        or inc in ALLOWED_PUBLIC_SYSTEM_HEADERS
        or ('/' not in inc and '.' not in inc)
    )


def _extract_comments(source):
    out, pos = [], 0
    for m in _CPP_COMMENT.finditer(source):
        out.append('\n' * source.count('\n', pos, m.start()))
        out.append(m.group(0))
        pos = m.end()
    return ''.join(out)


@dataclass(frozen=True)
class IncludeRule:
    match: object  # frozenset[str] or callable(inc) -> bool
    diagnostic: str
    prefixes: tuple = ('',)
    suffixes: tuple = ('',)
    exempt: tuple = ()
    only: tuple = ()


@dataclass(frozen=True)
class RegexRule:
    pattern: re.Pattern
    diagnostic: str
    prefixes: tuple = ('',)
    suffixes: tuple = ('',)
    exempt: tuple = ()
    only: tuple = ()
    view: str = 'code'
    call: bool = False
    skip_deleted_member: bool = False
    needles: tuple = ()


_THREAD_HDR_DIAG = (
    'forbidden threading header <{inc}> '
    '(all I/O runs on the single-threaded EventLoop; worker threads are confined to OffloadPool.cpp)'
)
_THREAD_SYM_DIAG = (
    'forbidden threading primitive "{match}" '
    '(single-threaded runtime; worker threads are confined to OffloadPool.cpp)'
)

RULES = {
    'header_hygiene': IncludeRule(
        _is_disallowed_public_include,
        'third-party header <{inc}> is not allowed in public header '
        '(keep third-party headers in .cpp files or allowlist explicitly)',
        prefixes=('include/',), suffixes=('.hpp',),
    ),
    'single_threaded': (
        IncludeRule(FORBIDDEN_THREAD_HEADERS, _THREAD_HDR_DIAG, exempt=(OFFLOAD_POOL_IMPL_PATH,)),
        IncludeRule(FORBIDDEN_THREAD_HEADERS - OFFLOAD_POOL_ALLOWED_THREAD_HEADERS,
                    _THREAD_HDR_DIAG, only=(OFFLOAD_POOL_IMPL_PATH,)),
        RegexRule(
            re.compile(f'{_PTHREAD_RE}|\\bstd\\s*::\\s*(?:thread|jthread|async|mutex|recursive_mutex|'
                       r'timed_mutex|shared_mutex|condition_variable|condition_variable_any)\b'),
            _THREAD_SYM_DIAG, exempt=(OFFLOAD_POOL_IMPL_PATH,),
            needles=('pthread_', 'thread', 'async', 'mutex', 'condition_variable'),
        ),
        RegexRule(
            re.compile(f'{_PTHREAD_RE}|\\bstd\\s*::\\s*(?:jthread|async|recursive_mutex|timed_mutex|'
                       r'shared_mutex|condition_variable_any)\b'),
            _THREAD_SYM_DIAG, only=(OFFLOAD_POOL_IMPL_PATH,),
            needles=('pthread_', 'thread', 'async', 'mutex', 'condition_variable'),
        ),
    ),
    'no_throwing_stdlib': (
        IncludeRule(frozenset({'regex'}),
                    'forbidden throwing header <{inc}> under -fno-exceptions '
                    '(throwing stdlib APIs abort under -fno-exceptions)'),
        RegexRule(re.compile(r'\bstd\s*::\s*(?:stoi|stol|stoll|stoul|stoull|stof|stod|stold|regex|wregex|smatch|cmatch)\b'),
                  'forbidden throwing stdlib symbol "{match}" under -fno-exceptions '
                  '(use std::from_chars or explicit parsing instead)',
                  needles=('stoi', 'stol', 'stoul', 'stof', 'stod', 'regex', 'smatch', 'cmatch')),
    ),
    'no_c_assert': (
        IncludeRule(frozenset({'cassert', 'assert.h'}),
                    'forbidden C assert header <{inc}> '
                    '(High-SNR Diagnostics / -fno-exceptions: return pike::Fail / pike::Status instead of assert)'),
        RegexRule(re.compile(r'(?<![.\w>])assert\s*\('),
                  'forbidden bare assert() call (High-SNR Diagnostics / -fno-exceptions: '
                  'assert() vanishes under -DNDEBUG or aborts without structured ErrorCode/frames; return pike::Fail instead)',
                  needles=('assert',)),
    ),
    'json_backend_isolation': IncludeRule(
        lambda inc: inc == 'yyjson.h' or inc.endswith('/yyjson.h'),
        f'direct <{{inc}}> include outside {JSON_BACKEND_IMPL_PATH} '
        '(include "pike/support/Json.hpp" instead so RFC-8259 escaping and arena RAII stay centralized)',
        exempt=(JSON_BACKEND_IMPL_PATH,),
    ),
    'no_bare_nolint': RegexRule(
        re.compile(r'\bNOLINT(?:NEXTLINE|BEGIN)?\b(?!\s*\([^)\n]+\))'),
        'bare "{match}" without explicit check name (specify checks explicitly, e.g. NOLINT(check-name))',
        view='comments', needles=('NOLINT',),
    ),
    'no_private_test_includes': IncludeRule(
        lambda inc: 'src' in pathlib.PurePosixPath(inc).parts,
        'tests/ must not include private src/ header "{inc}" '
        '(test through public include/pike/ seams only)',
    ),
    'blocking_process': RegexRule(
        re.compile(r'\b(?:fork|vfork|waitpid|waitid|popen|system)\s*\('),
        'forbidden blocking process call "{match}()" outside ProcDriver '
        '(spawn subprocesses via ProcDriver on EventLoop)',
        exempt=('src/support/ProcDriver.cpp', 'src/tui/TuiApp.cpp'), call=True,
        needles=('fork', 'waitpid', 'waitid', 'popen', 'system'),
    ),
    'blocking_wait': RegexRule(
        re.compile(r'(?<![.\w>])(?:sleep|usleep|nanosleep|select|pselect|poll|ppoll|epoll_wait|epoll_pwait)\s*\('),
        'forbidden blocking wait call "{match}()" outside EventLoop '
        '(suspend via EventLoop timers/fd watches and co_await)',
        exempt=('src/support/EventLoop.cpp',), call=True,
        needles=('sleep', 'select', 'poll'),
    ),
    'capturing_coroutine_lambdas': RegexRule(
        re.compile(r'\[\s*[^\s\]]+[^\]]*\]\s*(?:\([^)]*\))?\s*(?:mutable\s+)?(?:noexcept\s+)?->\s*(?:pike\s*::\s*)?Task\b'),
        'forbidden capturing lambda coroutine (C++ Core Guidelines CP.51: capturing lambda closures dangle '
        'across suspension; use a captureless [] lambda with explicit parameters or pass Task directly to StartTask)',
        needles=('Task',),
    ),
    'raw_heap_management': (
        RegexRule(re.compile(r'\bnew\b'),
                  'forbidden raw "new" expression (use std::make_unique / std::make_shared / value semantics instead)',
                  needles=('new',)),
        RegexRule(re.compile(r'\bdelete\b'),
                  'forbidden raw "delete" expression (use RAII smart pointers instead of manual delete)',
                  skip_deleted_member=True, needles=('delete',)),
        RegexRule(re.compile(r'(?<![.\w>])(?:\(\s*)?(?:(?:std)?\s*::\s*)?(?:malloc|calloc|realloc|free)(?:\s*\))?\s*\('),
                  'forbidden C heap allocator "{match}()" (use std::vector / std::string / std::unique_ptr instead)',
                  call=True, needles=('malloc', 'calloc', 'realloc', 'free')),
    ),
    'raw_fd_or_file_handles': (
        RegexRule(re.compile(r'(?<![.\w>])(?:\(\s*)?(?:::\s*)?close(?:\s*\))?\s*\('),
                  'forbidden raw close() call outside UniqueFd / ProcDriver (manage POSIX file descriptors with pike::UniqueFd)',
                  exempt=('include/pike/support/UniqueFd.hpp', 'src/support/ProcDriver.cpp'),
                  needles=('close',)),
        RegexRule(re.compile(r'(?<![.\w>])(?:\(\s*)?(?:(?:std)?\s*::\s*)?(?:fopen|fclose)(?:\s*\))?\s*\('),
                  'forbidden raw "{match}()" call outside UniqueFd.hpp '
                  '(manage FILE* streams with pike::OpenFile / pike::UniqueFile / pike::CloseFile)',
                  exempt=('include/pike/support/UniqueFd.hpp',), call=True,
                  needles=('fopen', 'fclose')),
    ),
    'ignored_permission_syscalls': RegexRule(
        re.compile(r'(?:\(\s*void\s*\)|static_cast\s*<\s*void\s*>\s*\()\s*(?:::\s*)?f?chmod\s*\('),
        'ignored chmod()/fchmod() return value (check the return code and fail closed with errno)',
        needles=('chmod',),
    ),
    'ignored_io_setup': (
        RegexRule(re.compile(r'(?:\(\s*void\s*\)|static_cast\s*<\s*void\s*>\s*\()\s*(?:[A-Za-z_]\w*(?:\.|->))?RegisterFd\s*\('),
                  'ignored RegisterFd() return value '
                  '(check the Status and fail closed so queued I/O is never stranded)',
                  needles=('RegisterFd',)),
        RegexRule(re.compile(r'(?:\(\s*void\s*\)|static_cast\s*<\s*void\s*>\s*\()\s*(?:::\s*)?fcntl\s*\([^;\n]*\bF_SETFL\b'),
                  'ignored fcntl(..., F_SETFL, ...) return value '
                  '(verify O_NONBLOCK setup or fail closed with errno)',
                  prefixes=('src/cli/', 'src/frontend/', 'src/support/', 'src/tui/'),
                  needles=('F_SETFL',)),
    ),
    'shared_bool_liveness_guard': RegexRule(
        re.compile(r'\b(?:std\s*::\s*)?shared_ptr\s*<\s*bool\s*>\s+[A-Za-z_]*alive\w*\b'),
        'forbidden shared_ptr<bool> liveness token "{match}" '
        '(use pike::LifetimeOwner<T> and pike::WeakHandle<T> from pike/support/LifetimeGuard.hpp)',
        needles=('shared_ptr',),
    ),
    'version_macro_ssot': RegexRule(
        re.compile(r'\bPIKE_VERSION_STRING\b'),
        f'direct PIKE_VERSION_STRING usage outside {VERSION_SSOT_HEADER} '
        '(include "pike/support/Version.hpp" and use pike::kVersion)',
        exempt=(VERSION_SSOT_HEADER,), needles=('PIKE_VERSION_STRING',),
    ),
    'run_until': RegexRule(
        re.compile(r'\bRunUntil\b'),
        'forbidden EventLoop::RunUntil call in core layer '
        '(co_await pike::Task<T> instead; RunUntil is confined to outer '
        'CLI/agents/test boundaries that drive sessions, not to library layers)',
        prefixes=_CORE_PREFIXES, exempt=('src/support/EventLoop.cpp', 'include/pike/support/EventLoop.hpp'),
        needles=('RunUntil',),
    ),
    'terminal_escapes': RegexRule(
        re.compile(r'\\x1[bB]|\\033|\\u001[bB]|\\e[\[\]()78]|\x1b'),
        'forbidden terminal escape sequence "{match}" in Headless Core '
        '(Headless Core knows nothing about terminal escape codes)',
        prefixes=_CORE_PREFIXES, view='comments_removed',
        needles=('\\x1', '\\033', '\\u001', '\\e', '\x1b'),
    ),
    'frontend_session_encapsulation': (
        IncludeRule(
            frozenset({'pike/session/SessionCoordinator.hpp'}),
            'frontend layer must not include "{inc}" directly '
            '(talk to sessions exclusively via SessionChannel, SessionCommand, and ReadModel)',
            prefixes=('include/pike/cli/', 'src/cli/', 'include/pike/tui/', 'src/tui/'),
        ),
        RegexRule(
            re.compile(r'\bSessionCoordinator\b'),
            'frontend layer must not reference "{match}" directly '
            '(talk to sessions exclusively via SessionChannel, SessionCommand, and ReadModel)',
            prefixes=('include/pike/cli/', 'src/cli/', 'include/pike/tui/', 'src/tui/'),
            needles=('SessionCoordinator',),
        ),
    ),
    'read_kernel_decoupling': IncludeRule(
        frozenset({'pike/support/EventLoop.hpp', 'pike/support/OffloadPool.hpp'}),
        'read projection kernel must stay decoupled from "{inc}" '
        '(keep ReadKernel executor-agnostic; dispatch on OffloadPool from ToolPipeline)',
        only=('src/tools/ReadKernel.hpp', 'src/tools/ReadText.cpp', 'src/tools/ReadRender.cpp'),
    ),
    'render_scheduler_minimal_includes': IncludeRule(
        lambda inc: inc.startswith('pike/') and inc not in {
            'pike/support/EventLoop.hpp', 'pike/support/LifetimeGuard.hpp',
        },
        'RenderScheduler.hpp must depend only on EventLoop and LifetimeGuard (found "{inc}")',
        only=('include/pike/tui/internal/RenderScheduler.hpp',),
    ),
    'raw_timer_cancel': RegexRule(
        re.compile(r'\bCancelTimer\s*\('),
        'forbidden raw "{match}()" outside support/RenderScheduler '
        '(use RAII pike::ScopedLoopTimer from pike/support/ScopedLoopTimer.hpp instead of manual OpId timer cancellation)',
        exempt=(
            'include/pike/support/EventLoop.hpp',
            'include/pike/support/OffloadPool.hpp',
            'include/pike/support/ScopedLoopTimer.hpp',
            'include/pike/support/Task.hpp',
            'src/support/EventLoop.cpp',
            'src/tui/RenderScheduler.cpp',
            'src/tui/TuiController.cpp',
        ),
        call=True, needles=('CancelTimer',),
    ),
    'private_pimpl': RegexRule(
        re.compile(r'\b(?:struct|class)\s+Impl\s*;'),
        'forbidden private-only Pimpl forward declaration "{match}" under src/ '
        '(keep Pimpl firewalls confined to public include/pike/ facades)',
        prefixes=('src/',), suffixes=('.hpp',), needles=('Impl',),
    ),
}

SOURCE_RULE_GROUPS = (
    'header_hygiene', 'single_threaded', 'blocking_process', 'blocking_wait',
    'no_throwing_stdlib', 'no_c_assert', 'capturing_coroutine_lambdas',
    'raw_heap_management', 'raw_fd_or_file_handles', 'ignored_permission_syscalls',
    'ignored_io_setup', 'shared_bool_liveness_guard', 'json_backend_isolation',
    'no_bare_nolint', 'version_macro_ssot', 'run_until', 'terminal_escapes',
    'frontend_session_encapsulation', 'read_kernel_decoupling',
    'render_scheduler_minimal_includes', 'raw_timer_cancel', 'private_pimpl',
)

_VIEW_BUILDERS = {
    'code': strip_comments_and_literals,
    'comments_removed': strip_comments,
    'comments': _extract_comments,
}


def check_rules(rel_path, source, *groups, includes=None, views=None):
    scans = {'raw': source, **(views or {})}
    cached_includes = includes
    errors = []
    for group in groups:
        entry = RULES[group]
        for rule in (entry if isinstance(entry, tuple) else (entry,)):
            if rule.only and rel_path not in rule.only:
                continue
            if not rel_path.startswith(rule.prefixes) or rel_path in rule.exempt:
                continue
            if isinstance(rule, IncludeRule):
                if not rel_path.endswith(rule.suffixes):
                    continue
                if cached_includes is None:
                    cleaned = scans.setdefault('comments_removed', strip_comments(source))
                    cached_includes = list(iter_includes(source, cleaned=cleaned))
                for line_no, inc in cached_includes:
                    matched = rule.match(inc) if callable(rule.match) else (inc in rule.match)
                    if matched:
                        errors.append(f'{rel_path}:{line_no}: {rule.diagnostic.format(inc=inc)}')
            else:
                if not rel_path.endswith(rule.suffixes):
                    continue
                if rule.view == 'comments' and rule.needles and not any(n in source for n in rule.needles):
                    continue
                text = scans.get(rule.view)
                if text is None:
                    text = scans[rule.view] = _VIEW_BUILDERS[rule.view](source)
                if rule.needles and not any(n in text for n in rule.needles):
                    continue
                for m in rule.pattern.finditer(text):
                    if rule.skip_deleted_member and text[:m.start()].rstrip().endswith('='):
                        continue
                    raw_match = text[m.start():m.end()]
                    token = raw_match.rstrip('(').strip() if rule.call else raw_match
                    line = text.count('\n', 0, m.start()) + 1
                    errors.append(f'{rel_path}:{line}: {rule.diagnostic.format(match=token)}')
    return errors


def classify_layer(rel_path):
    parts = pathlib.PurePosixPath(rel_path).parts
    if len(parts) >= 3 and parts[:2] == ('include', 'pike') and parts[2] in LAYER_ALLOWED_PIKE_SUBDIRS:
        return parts[2]
    if len(parts) >= 2 and parts[0] == 'src' and parts[1] in LAYER_ALLOWED_PIKE_SUBDIRS:
        return parts[1]
    return None


def check_source_layering(rel_path, source, *, includes=None, repo_root=ROOT):
    layer = classify_layer(rel_path)
    if layer is None:
        return []
    allowed = LAYER_ALLOWED_PIKE_SUBDIRS[layer]
    allowed_desc = ', '.join(sorted(allowed)) or 'none'
    label = layer if layer == 'app' else f'pike_{layer}'
    rel_dir = (repo_root / rel_path).parent if repo_root is not None else None
    errors = []
    for line_no, inc in (iter_includes(source) if includes is None else includes):
        parts = pathlib.PurePosixPath(inc).parts
        if '..' in parts or inc.startswith('src/'):
            errors.append(f'{rel_path}:{line_no}: forbidden parent/src traversal in #include "{inc}" '
                          '(include a public header under include/pike/<layer>/ instead)')
        elif inc in TUI_ONLY_THIRD_PARTY_HEADERS and layer != 'tui':
            errors.append(f'{rel_path}:{line_no}: layer {label} must not include "{inc}" '
                          '(confined strictly to pike_tui)')
        elif inc in TOOLS_ONLY_THIRD_PARTY_HEADERS and layer != 'tools':
            errors.append(f'{rel_path}:{line_no}: layer {label} must not include "{inc}" '
                          '(confined strictly to pike_tools; no scripting VM outside pike_tools)')
        elif inc.startswith('pike/'):
            sub = parts[1] if len(parts) >= 3 else ''
            if len(parts) >= 4 and parts[2] == 'internal' and sub != layer:
                errors.append(f'{rel_path}:{line_no}: layer {label} must not include "{inc}" '
                              f'(include/pike/{sub}/internal/ is visible only to pike_{sub} and tests; '
                              f'promote the contract to include/pike/{sub}/ if another layer needs it)')
            elif (len(parts) >= 4 and parts[2] == 'internal'
                  and rel_path.startswith(f'include/pike/{layer}/')
                  and not rel_path.startswith(f'include/pike/{layer}/internal/')):
                errors.append(f'{rel_path}:{line_no}: public header must not include internal header "{inc}" '
                              f'(that would expose it to every layer that includes {rel_path})')
            elif sub not in allowed:
                errors.append(f'{rel_path}:{line_no}: layer {label} must not include "{inc}" '
                              f'(allowed pike/* layers: {allowed_desc}; move shared contract to a lower layer)')
            elif (rel_path.startswith(f'include/pike/{layer}/')
                  and sub in PUBLIC_HEADER_FORBIDDEN_PIKE_SUBDIRS.get(layer, ())):
                errors.append(f'{rel_path}:{line_no}: public header in {label} must not include "{inc}" '
                              f'({label} links pike_{sub} strictly PRIVATE; keep pike/{sub}/ includes inside src/{layer}/)')
            elif repo_root is not None and not (repo_root / 'include' / inc).is_file():
                errors.append(f'{rel_path}:{line_no}: "{inc}" is not a public header under include/ '
                              f'(expose it under include/{inc} or keep usage inside its owning layer)')
        elif (rel_path.startswith('src/') and inc.endswith('.hpp')
              and rel_dir is not None and rel_dir.is_dir() and not (rel_dir / inc).is_file()):
            errors.append(f'{rel_path}:{line_no}: private header "{inc}" does not belong to '
                          f'{rel_dir.relative_to(repo_root).as_posix()} '
                          '(move the interface to include/pike/<layer>/ if shared across layers)')
    return errors


def _count_call_args(source, open_idx):
    open_ch = source[open_idx]
    close_map = {')': '(', '}': '{', ']': '['}
    depths = {'(': 0, '{': 0, '[': 0}
    depths[open_ch] = 1
    has_token, commas = False, 0
    for ch in source[open_idx + 1:]:
        if ch in depths:
            depths[ch] += 1
            has_token = True
        elif ch in close_map:
            opener = close_map[ch]
            depths[opener] -= 1
            if opener == open_ch and depths[opener] == 0:
                return (commas + 1) if has_token else 0
            depths[opener] = max(0, depths[opener])
        elif ch == ',' and (depths['('] + depths['{']) == 1 and depths['['] == 0:
            commas += 1
        elif not ch.isspace():
            has_token = True
    return None


def _check_fs_nonthrowing(rel_path, code_only):
    if 'filesystem' not in code_only and 'fs::' not in code_only and 'fs ' not in code_only and 'fs\t' not in code_only and 'fs\n' not in code_only:
        return []
    errors = []
    suffix = '(pass std::error_code so filesystem errors do not abort under -fno-exceptions)'
    for m in _FS_CALL_RE.finditer(code_only):
        min_args = FS_MIN_NONTHROWING_ARGS.get(m.group(1))
        if min_args is not None:
            argc = _count_call_args(code_only, m.end() - 1)
            if argc is not None and argc < min_args:
                line_no = code_only.count('\n', 0, m.start()) + 1
                errors.append(f'{rel_path}:{line_no}: throwing std::filesystem::{m.group(1)}() overload without std::error_code {suffix}')
    for m in _FS_DIR_ITER_RE.finditer(code_only):
        if _count_call_args(code_only, m.end() - 1) == 1:
            line_no = code_only.count('\n', 0, m.start()) + 1
            errors.append(f'{rel_path}:{line_no}: throwing 1-argument std::filesystem::{m.group(1)} constructor without std::error_code {suffix}')
    return errors


def check_no_throwing_stdlib(rel_path, source, *, includes=None, code_only=None):
    code = strip_comments_and_literals(source) if code_only is None else code_only
    return (
        check_rules(rel_path, source, 'no_throwing_stdlib', includes=includes, views={'code': code})
        + _check_fs_nonthrowing(rel_path, code)
    )


def check_no_orphan_public_headers(source_entries, *, includes_by_path=None):
    public_headers, included = set(), set()
    for rel_path, source in source_entries:
        if rel_path.startswith('include/pike/') and rel_path.endswith('.hpp'):
            public_headers.add(rel_path)
        incs = includes_by_path[rel_path] if includes_by_path is not None else iter_includes(source)
        for _, inc in incs:
            if inc.startswith('pike/') and (target := 'include/' + inc) != rel_path:
                included.add(target)
    return [
        f'{hdr}: orphan public header with no production include under include/ or src/ '
        '(remove dead code or wire it into a production module)'
        for hdr in sorted(public_headers - included - ORPHAN_PUBLIC_HEADER_ALLOWLIST)
    ]


def check_no_orphan_private_headers(source_entries, *, includes_by_path=None):
    private_headers, included = set(), set()
    for rel_path, source in source_entries:
        p = pathlib.PurePosixPath(rel_path)
        if not (p.parts and p.parts[0] == 'src'):
            continue
        if p.suffix == '.hpp':
            private_headers.add(rel_path)
        incs = includes_by_path[rel_path] if includes_by_path is not None else iter_includes(source)
        for _, inc in incs:
            if (inc.endswith('.hpp') or inc.endswith('.h')) and not inc.startswith('pike/'):
                for base in (p.parent, pathlib.PurePosixPath('src')):
                    if (cand := (base / inc).as_posix()) != rel_path:
                        included.add(cand)
    return [
        f'{hdr}: orphan private header with no production include under src/ '
        '(remove dead code or include it from its owning module)'
        for hdr in sorted(private_headers - included)
    ]


def _extract_top_level_struct_fields(code, start):
    depth, body = 1, []
    for ch in code[start:]:
        depth += (ch == '{') - (ch == '}')
        if depth == 0:
            break
        body.append(ch if depth == 1 and ch not in '{}' else ' ')
    fields = []
    for raw_stmt in ''.join(body).split(';'):
        stmt = raw_stmt.strip()
        if not stmt or stmt.startswith(_CONFIG_NON_FIELD_PREFIXES):
            continue
        head = stmt.split('=', 1)[0].strip()
        if '(' not in head and (m := _CONFIG_FIELD_NAME_RE.search(head)):
            fields.append(m.group(1))
    return fields


def check_no_dead_public_config_fields(source_entries, *, code_by_path=None):
    src_tokens = set()
    for rel_path, source in source_entries:
        if rel_path.startswith('src/'):
            code = code_by_path[rel_path] if code_by_path is not None else strip_comments_and_literals(source)
            src_tokens.update(re.findall(r'[A-Za-z_][A-Za-z0-9_]*', code))
    errors = []
    for rel_path, source in source_entries:
        if not (rel_path.startswith('include/pike/') and rel_path.endswith('.hpp')):
            continue
        code = code_by_path[rel_path] if code_by_path is not None else strip_comments_and_literals(source)
        for m in _PUBLIC_CONFIG_STRUCT_RE.finditer(code):
            line_no = code.count('\n', 0, m.start()) + 1
            for field in _extract_top_level_struct_fields(code, m.end()):
                if field not in src_tokens:
                    errors.append(f'{rel_path}:{line_no}: public config field "{m.group(1)}::{field}" '
                                  'has no reference under src/ (remove dead public Config fields)')
    return errors


def count_lines(source):
    return source.count('\n') + (1 if source and not source.endswith('\n') else 0)


def check_file_line_budgets(line_counts, budgets=None, max_lines=MAX_FILE_LINES):
    budgets = FILE_LINE_BUDGETS if budgets is None else budgets
    errors = []
    for rel_path, lines in sorted(line_counts.items()):
        budget = budgets.get(rel_path)
        if budget is None:
            if lines > max_lines:
                errors.append(f'{rel_path}: {lines} lines exceeds the {max_lines}-line file limit '
                              '(split it along a responsibility seam; do not add a FILE_LINE_BUDGETS entry)')
            continue
        frozen = -(-lines // 100) * 100
        if lines <= max_lines:
            errors.append(f'{rel_path}: now {lines} lines, within the {max_lines}-line limit '
                          '(remove its FILE_LINE_BUDGETS entry)')
        elif lines > budget:
            errors.append(f'{rel_path}: {lines} lines exceeds its frozen budget of {budget} '
                          '(this file may only shrink: move a responsibility into its own file; '
                          'do not raise FILE_LINE_BUDGETS)')
        elif frozen < budget:
            errors.append(f'{rel_path}: shrank to {lines} lines (lower its FILE_LINE_BUDGETS entry to {frozen})')
    errors.extend(f'{rel_path}: FILE_LINE_BUDGETS entry for a file that no longer exists (remove it)'
                  for rel_path in sorted(budgets.keys() - line_counts.keys()))
    return errors


def check_env_reads(rel_path, code, budgets=None):
    budgets = ENV_READ_BUDGETS if budgets is None else budgets
    allowed = budgets.get(rel_path, 0)
    if classify_layer(rel_path) not in ENV_READ_LAYERS or not rel_path.startswith('src/'):
        return []
    matches = list(_ENV_READ_RE.finditer(code)) if 'getenv' in code else []
    if len(matches) > allowed:
        line_no = code.count('\n', 0, matches[allowed].start()) + 1
        return [f'{rel_path}:{line_no}: environment read #{len(matches)} in Headless Core, {allowed} allowed '
                '(resolve the value in pike_config or the frontend and pass it down; '
                'do not raise ENV_READ_BUDGETS)']
    if len(matches) < allowed:
        return [f'{rel_path}: {len(matches)} environment read(s) left '
                f'(lower its ENV_READ_BUDGETS entry from {allowed}' + (', or remove it)' if not matches else ')')]
    return []


def check_duplicate_test_cases(test_sources):
    errors, seen = [], {}
    for rel_path, source in test_sources:
        if 'TEST_CASE' not in source:
            continue
        cleaned = strip_comments(source)
        line_no, pos = 1, 0
        for m in _TEST_CASE_RE.finditer(cleaned):
            line_no += cleaned.count('\n', pos, m.start())
            pos = m.start()
            name = ''.join(_STRING_PART_RE.findall(m.group(1)))
            loc = f'{rel_path}:{line_no}'
            if name in seen:
                errors.append(f'{loc}: duplicate TEST_CASE name "{name}" (first defined at {seen[name]})')
            else:
                seen[name] = loc
    return errors


def check_markdown_links(rel_path, markdown_text, repo_root=ROOT):
    cleaned = _MD_INLINE_CODE_RE.sub(lambda m: ' ' * len(m.group(0)), _MD_FENCE_RE.sub(_preserve_newlines, markdown_text))
    base_dir = (repo_root / rel_path).parent
    errors = []
    for m in _MD_LINK_RE.finditer(cleaned):
        raw = m.group(1).strip()
        if not raw:
            continue
        target = raw[1:raw.index('>')].strip() if raw.startswith('<') and '>' in raw else raw.split()[0]
        if not target or target.startswith('#') or re.match(r'^[a-zA-Z][a-zA-Z0-9+.-]*:', target):
            continue
        path_part = target.split('#', 1)[0].split('?', 1)[0]
        if path_part and not (base_dir / path_part).resolve().exists():
            line_no = cleaned.count('\n', 0, m.start()) + 1
            errors.append(f'{rel_path}:{line_no}: broken relative link "{target}" (target does not exist)')
    return errors


def check_public_view_lifetimebound(rel_path, source):
    if not (rel_path.startswith('include/pike/') and rel_path.endswith('.hpp')):
        return []
    cleaned = strip_comments(source)
    errors = []
    for m in _PUBLIC_VIEW_METHOD_RE.finditer(cleaned):
        decl = ' '.join(m.group(0).split())
        name = m.group(1)
        if 'PIKE_LIFETIMEBOUND' in decl or (rel_path, name) in PUBLIC_VIEW_LIFETIMEBOUND_ALLOWLIST:
            continue
        line_no = cleaned.count('\n', 0, m.start()) + 1
        raw_line = source.splitlines()[line_no - 1] if line_no <= len(source.splitlines()) else ''
        if 'non-owning view' in raw_line.lower():
            continue
        errors.append(
            f'{rel_path}:{line_no}: public view accessor "{name}()" returning std::string_view/std::span '
            'must carry PIKE_LIFETIMEBOUND (from pike/support/LifetimeGuard.hpp)'
        )
    return errors


def collect_accepted_adrs(repo_root=ROOT):
    adr_dir = repo_root / 'docs' / 'adr'
    if not adr_dir.is_dir():
        return frozenset(), []
    seen, errors = {}, []
    for path in sorted(adr_dir.iterdir()):
        if not path.is_file() or path.suffix != '.md':
            continue
        rel = path.relative_to(repo_root).as_posix()
        m = _ADR_FILE_RE.match(path.name)
        if not m:
            errors.append(f'{rel}: ADR filename must match NNNN-kebab-case.md')
            continue
        adr_id = m.group(1)
        if adr_id in seen:
            errors.append(f'{rel}: duplicate ADR-{adr_id} (first defined at {seen[adr_id]})')
            continue
        try:
            text = path.read_text(encoding='utf-8')
        except (OSError, UnicodeError) as exc:
            errors.append(f'{rel}: {exc}')
            continue
        sm = _ADR_STATUS_RE.search(text)
        status = sm.group(1).strip() if sm else ''
        if status != 'accepted':
            errors.append(f'{rel}: ADR-{adr_id} must have "Status: accepted" (got {status!r}; '
                          'delete superseded/deprecated ADRs rather than retaining historical baggage)')
            continue
        seen[adr_id] = rel
    return frozenset(seen), errors


def check_adr_references(rel_path, text, valid_adr_ids):
    if 'ADR-' not in text:
        return []
    valid_list = ', '.join(f'ADR-{i}' for i in sorted(valid_adr_ids)) or 'none'
    return [
        f'{rel_path}:{text.count(chr(10), 0, m.start()) + 1}: reference to non-existent or superseded '
        f'ADR-{m.group(1)} (accepted ADRs: {valid_list})'
        for m in _ADR_REF_RE.finditer(text) if m.group(1) not in valid_adr_ids
    ]


def check_cmake_layer_dag_sync(rel_path, cmake_text):
    cleaned = _CMAKE_COMMENT_RE.sub(_preserve_newlines, cmake_text)
    cmake_layers, errors = {}, []
    for m in _CMAKE_ALLOWED_LAYER_RE.finditer(cleaned):
        layer = m.group(1)
        if layer in cmake_layers:
            errors.append(f'{rel_path}:{cleaned.count(chr(10), 0, m.start()) + 1}: duplicate _allowed_pike_{layer} definition')
            continue
        raw = m.group(2).strip()
        deps = {t.removeprefix('pike_') for tok in raw.split() if (t := tok.strip('"'))} if raw and raw != '""' else set()
        cmake_layers[layer] = frozenset(deps)
    expected = {layer: allowed - {layer} for layer, allowed in LAYER_ALLOWED_PIKE_SUBDIRS.items() if layer != 'app'}
    for layer in sorted(expected.keys() | cmake_layers.keys()):
        if layer not in cmake_layers:
            errors.append(f'{rel_path}: missing _allowed_pike_{layer} definition '
                          '(must match LAYER_ALLOWED_PIKE_SUBDIRS in scripts/check_architecture_rules.py)')
        elif layer not in expected:
            errors.append(f'{rel_path}: unexpected _allowed_pike_{layer} definition not in LAYER_ALLOWED_PIKE_SUBDIRS')
        elif cmake_layers[layer] != expected[layer]:
            errors.append(f'{rel_path}: _allowed_pike_{layer} ({sorted(cmake_layers[layer])}) drifted from '
                          f'LAYER_ALLOWED_PIKE_SUBDIRS[{layer!r}] ({sorted(expected[layer])})')
    return errors


def check_cmake_no_test_src_includes(rel_path, content):
    errors = []
    for m in _CMAKE_TEST_INC_RE.finditer(content):
        base_line = content.count('\n', 0, m.start(1)) + 1
        for offset, raw_line in enumerate(m.group(1).splitlines()):
            if re.search(r'(?:^|[/\s])src(?:/|\s|$)', raw_line.split('#', 1)[0]):
                errors.append(f'{rel_path}:{base_line + offset}: pike_tests must not add src/ include '
                              'directories (zero private test includes)')
    return errors


def _extract_template_arg(text, lt_pos):
    depth, idx = 1, lt_pos + 1
    while idx < len(text) and depth > 0:
        if text[idx] == '<':
            depth += 1
        elif text[idx] == '>':
            depth -= 1
        idx += 1
    return text[lt_pos + 1:idx - 1] if depth == 0 else None


def check_duplicate_json_codec_specializations(entries, code_by_path=None):
    seen, errors = {}, []
    for rel, content in entries:
        code = code_by_path[rel] if code_by_path and rel in code_by_path else strip_comments_and_literals(content)
        if 'JsonStruct' not in code and 'JsonValueCodec' not in code:
            continue
        aliases = {m.group(1): re.sub(r'\s+', '', m.group(2)) for m in _NS_ALIAS_RE.finditer(code)}
        for m in _JSON_CODEC_SPEC_RE.finditer(code):
            raw_arg = _extract_template_arg(code, m.end() - 1)
            if raw_arg is None:
                continue
            canon = re.sub(r'\s*::\s*', '::', re.sub(r'\s+', ' ', raw_arg).strip()).removeprefix('::')
            for alias, target in aliases.items():
                canon = re.sub(rf'\b{re.escape(alias)}::', f'{target}::', canon)
            key = (m.group(1), canon)
            line_no = code.count('\n', 0, m.start()) + 1
            if key in seen:
                prev_rel, prev_line = seen[key]
                errors.append(
                    f'{rel}:{line_no}: duplicate {key[0]}<{canon}> specialization '
                    f'(ODR hazard; already specialized at {prev_rel}:{prev_line})'
                )
            else:
                seen[key] = (rel, line_no)
    return errors


def _read_entries(paths, errors):
    out = []
    for path in paths:
        rel = path.relative_to(ROOT).as_posix()
        try:
            out.append((rel, path.read_text(encoding='utf-8')))
        except (OSError, UnicodeError) as exc:
            errors.append(f'{rel}: {exc}')
    return out


def main():
    valid_adr_ids, errors = collect_accepted_adrs(ROOT)

    source_paths = collect_files(ROOT, ('include', 'src'))
    source_entries = _read_entries(source_paths, errors)
    includes_by_path, code_by_path, line_counts = {}, {}, {}
    for rel, content in source_entries:
        cleaned = strip_comments(content)
        includes = includes_by_path[rel] = list(iter_includes(content, cleaned=cleaned))
        code = code_by_path[rel] = strip_comments_and_literals(content)
        errors.extend(check_rules(rel, content, *SOURCE_RULE_GROUPS, includes=includes,
                                  views={'comments_removed': cleaned, 'code': code}))
        errors.extend(_check_fs_nonthrowing(rel, code))
        errors.extend(check_source_layering(rel, content, includes=includes))
        errors.extend(check_public_view_lifetimebound(rel, content))
        errors.extend(check_adr_references(rel, content, valid_adr_ids))
        errors.extend(check_env_reads(rel, code))
        line_counts[rel] = count_lines(content)
    errors.extend(f'{rel}: ENV_READ_BUDGETS entry for a file that no longer exists (remove it)'
                  for rel in sorted(ENV_READ_BUDGETS.keys() - code_by_path.keys()))
    errors.extend(check_no_orphan_public_headers(source_entries, includes_by_path=includes_by_path))
    errors.extend(check_no_orphan_private_headers(source_entries, includes_by_path=includes_by_path))
    errors.extend(check_no_dead_public_config_fields(source_entries, code_by_path=code_by_path))
    errors.extend(check_duplicate_json_codec_specializations(source_entries, code_by_path=code_by_path))

    markdown_paths = [
        p for p in (
            ROOT / 'AGENTS.md',
            ROOT / 'CODING_STANDARDS.md',
            ROOT / 'GLOSSARY.md',
            ROOT / 'README.md',
        ) if p.exists()
    ]
    markdown_paths.extend(collect_files(ROOT, ('docs',), suffixes=('.md',)))
    for rel, text in _read_entries(markdown_paths, errors):
        errors.extend(check_markdown_links(rel, text, ROOT))
        errors.extend(check_adr_references(rel, text, valid_adr_ids))

    test_paths = collect_files(ROOT, ('tests',))
    test_sources = []
    for rel, text in _read_entries(test_paths, errors):
        line_counts[rel] = count_lines(text)
        if rel.endswith('.cpp'):
            test_sources.append((rel, text))
        errors.extend(check_rules(rel, text, 'capturing_coroutine_lambdas', 'version_macro_ssot',
                                  'no_private_test_includes'))
        errors.extend(check_adr_references(rel, text, valid_adr_ids))
    errors.extend(check_duplicate_test_cases(test_sources))
    errors.extend(check_file_line_budgets(line_counts))

    build_paths = ([ROOT / 'CMakeLists.txt'] if (ROOT / 'CMakeLists.txt').exists() else [])
    build_paths.extend(collect_files(ROOT, ('cmake',), suffixes=('.cmake',)))
    build_paths.extend(collect_files(ROOT, ('.github',), suffixes=('.yml',)))
    for rel, text in _read_entries(build_paths, errors):
        errors.extend(check_adr_references(rel, text, valid_adr_ids))
        if rel == 'CMakeLists.txt':
            errors.extend(check_cmake_no_test_src_includes(rel, text))
        elif rel == 'cmake/ArchitectureBoundary.cmake':
            errors.extend(check_cmake_layer_dag_sync(rel, text))

    self_path = pathlib.Path(__file__).resolve()
    errors.extend(check_adr_references(self_path.relative_to(ROOT).as_posix(),
                                       self_path.read_text(encoding='utf-8'), valid_adr_ids))

    if errors:
        print('\n'.join(errors), file=sys.stderr)
        return 1
    print(f'PASS: architecture rules ({len(source_paths)} source files + '
          f'{len(test_paths)} test files + {len(markdown_paths)} markdown docs)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
