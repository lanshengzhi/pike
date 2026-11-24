#!/usr/bin/env python3
"""Enforce Pike's deliberately narrow inline std::visit convention."""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
# Lex comments and literals as units, so their punctuation cannot imitate code.
TOKEN = re.compile(r'''\s+|//[^\n]*|/\*[\s\S]*?\*/|(?:u8|u|U|L)?R"([^\s()\\]{0,16})\([\s\S]*?\)\1"|(?:u8|u|U|L)?"(?:\\[\s\S]|[^"\\])*"|(?:u8|u|U|L)?'(?:\\[\s\S]|[^'\\])*'|[A-Za-z_]\w*|::|&&|\|\||->|[^\s]''')


def tokens(source):
    out = []
    line = 1
    pos = 0
    for m in TOKEN.finditer(source):
        tok = m.group()
        if not tok.isspace() and not tok.startswith(('//', '/*')):
            start = m.start()
            line += source.count('\n', pos, start)
            pos = start
            out.append((tok, line))
    return out


class Invalid(Exception):
    pass


def check(source):
    if 'visit' not in source:
        return []
    ts = tokens(source)
    t = [x[0] for x in ts]
    errors = []

    def group(i, opening, closing):
        if i >= len(t) or t[i] != opening:
            raise Invalid('expected ' + opening)
        depth = 1
        i += 1
        while i < len(t) and depth:
            if t[i] == opening:
                depth += 1
            elif t[i] == closing:
                depth -= 1
            i += 1
        if depth:
            raise Invalid('unclosed ' + opening)
        return i

    def visitor(i):
        # std::visit([captures](const auto& name) ... { using T = ...; if ... }, ...)
        i += 3
        if t[i] != '(':
            raise Invalid('expected call')
        i += 1
        i = group(i, '[', ']')
        start = i
        i = group(i, '(', ')')
        params = t[start + 1:i - 1]
        if len(params) != 4 or params[:3] != ['const', 'auto', '&']:
            raise Invalid('visitor must take one const auto& parameter')
        name = params[3]
        # Optional trailing return type, up to the lambda body.
        if i < len(t) and t[i] == '->':
            i += 1
            while i < len(t) and t[i] != '{':
                i += 1
        if i >= len(t) or t[i] != '{':
            raise Invalid('expected inline lambda body')
        i += 1
        expected = ['using', 'T', '=', 'std', '::', 'decay_t', '<',
                    'decltype', '(', name, ')', '>', ';']
        if t[i:i + len(expected)] != expected:
            raise Invalid('expected using T = std::decay_t<decltype(parameter)>')
        i += len(expected)
        while True:
            if t[i:i + 3] != ['if', 'constexpr', '(']:
                raise Invalid('expected if constexpr type dispatch')
            start = i + 3
            i = group(i + 2, '(', ')')
            condition = t[start:i - 1]
            # Each condition must be an OR of exact std::is_same_v<T, Type> tests.
            parts = []
            part = []
            for token in condition:
                if token == '||':
                    parts.append(part)
                    part = []
                else:
                    part.append(token)
            parts.append(part)
            for part in parts:
                if (part[:6] != ['std', '::', 'is_same_v', '<', 'T', ',']
                        or part[-1:] != ['>'] or len(part) < 8
                        or any(not re.fullmatch(r'[A-Za-z_]\w*|::', x) for x in part[6:-1])):
                    raise Invalid('condition must explicitly compare T to named types')
            i = group(i, '{', '}')
            if t[i] != 'else':
                raise Invalid('missing terminal else')
            i += 1
            if t[i] == 'if':
                continue
            end = group(i, '{', '}')
            body = t[i + 1:end - 1]
            prefix = ['static_assert', '(', 'kAlwaysFalse', '<', 'T', '>']
            if (body[:6] != prefix or body[-2:] != [')', ';']
                    or len(body) != 10 or body[6] != ',' or not body[7].startswith('"')):
                raise Invalid('terminal else must contain only static_assert(kAlwaysFalse<T>, "...")')
            if t[end:end + 2] != ['}', ',']:
                raise Invalid('dispatch must end the lambda and be the visitor argument')
            return

    for i in range(len(t) - 2):
        if t[i:i + 3] == ['std', '::', 'visit']:
            try:
                visitor(i)
            except (Invalid, IndexError) as exc:
                errors.append(
                    f'{ts[i][1]}: {exc or "incomplete visit"} '
                    f'(use inline lambda with if constexpr std::is_same_v<T, ...> + '
                    f'static_assert(kAlwaysFalse<T>, "...") from pike/support/AlwaysFalse.hpp)'
                )
    return errors


def main():
    paths = [pathlib.Path(p) for p in sys.argv[1:]] or sorted(
        p for directory in ('src', 'include') for p in (ROOT / directory).rglob('*')
        if p.suffix in ('.cpp', '.hpp'))
    count = 0
    for path in paths:
        try:
            errors = check(path.read_text(encoding='utf-8'))
        except (OSError, UnicodeError) as exc:
            print(f'{path}: {exc}', file=sys.stderr)
            count += 1
            continue
        for error in errors:
            print(f'{path}:{error}', file=sys.stderr)
            count += 1
    if count:
        return 1
    print(f'PASS: variant visitor convention ({len(paths)} files)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
