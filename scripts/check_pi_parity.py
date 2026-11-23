#!/usr/bin/env python3
"""Enforce four-way parity between pinned pi Spec Snapshots, Parity Manifests,
C++ Wire Structs / constexpr tables, and reference documentation (ADR-0013)."""
import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

_CPP_COMMENT_RE = re.compile(r'//[^\n]*|/\*[\s\S]*?\*/')
_DOC_TABLE_KEY_RE = re.compile(r'^[ \t]*\|\s*`([^`]+)`\s*\|', re.MULTILINE)


def _strip_cpp_comments(text: str) -> str:
    return _CPP_COMMENT_RE.sub('', text)


def _extract_brace_body(cleaned: str, start_pos: int) -> str | None:
    """Return text inside `{ ... }` starting immediately after the opening `{`,
    ignoring braces inside C++ string and character literals."""
    pos = start_pos
    depth = 1
    in_quote: str | None = None
    escaped = False
    n = len(cleaned)
    while pos < n and depth > 0:
        ch = cleaned[pos]
        if in_quote is not None:
            if escaped:
                escaped = False
            elif ch == '\\':
                escaped = True
            elif ch == in_quote:
                in_quote = None
        else:
            if ch in ('"', "'"):
                in_quote = ch
            elif ch == '{':
                depth += 1
            elif ch == '}':
                depth -= 1
        pos += 1
    if depth != 0:
        return None
    return cleaned[start_pos:pos - 1]


def extract_cpp_struct_fields(cpp_text: str, struct_name: str) -> set[str] | None:
    """Extract direct member field names of `struct <struct_name> { ... };`."""
    cleaned = _strip_cpp_comments(cpp_text)
    m = re.search(rf'\bstruct\s+{re.escape(struct_name)}\s*\{{', cleaned)
    if not m:
        return None
    body = _extract_brace_body(cleaned, m.end())
    if body is None:
        return None
    fields: set[str] = set()
    # Split top-level statements inside the struct body (ignoring brace initializers).
    stmt_buf: list[str] = []
    inner_depth = 0
    for ch in body:
        if ch == '{':
            inner_depth += 1
        elif ch == '}':
            inner_depth -= 1
        elif ch == ';' and inner_depth == 0:
            stmt = ''.join(stmt_buf).strip()
            stmt_buf = []
            if not stmt or stmt.startswith(('using ', 'static_assert', 'friend ', 'struct ', 'enum ')):
                continue
            stmt = re.sub(r'=[\s\S]*$', '', stmt).strip()
            if '(' in stmt:
                continue  # skip member functions / operators
            ident_match = re.search(r'([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^\]]*\])?$', stmt)
            if ident_match:
                fields.add(ident_match.group(1))
        elif inner_depth == 0:
            stmt_buf.append(ch)
    return fields


def extract_cpp_string_array(cpp_text: str, symbol_name: str) -> set[str] | None:
    """Extract string literals from a `constexpr std::array<..., N> <symbol_name> = { ... };`."""
    cleaned = _strip_cpp_comments(cpp_text)
    m = re.search(rf'\b{re.escape(symbol_name)}\s*(?:\[[^\]]*\])?\s*=\s*\{{', cleaned)
    if not m:
        return None
    body = _extract_brace_body(cleaned, m.end())
    if body is None:
        return None
    return set(re.findall(r'"([^"]+)"', body))


def extract_cpp_record_field_strings(
    cpp_text: str,
    symbol_name: str,
    field_name: str | None = None,
) -> set[str] | None:
    """Extract string values from a `constexpr` table `<symbol_name> = { ... };`.

    When `field_name` is set, extracts designated initializers `.<field_name> = "..."`;
    otherwise falls back to extracting all string literals in the array.
    """
    if not field_name:
        return extract_cpp_string_array(cpp_text, symbol_name)
    cleaned = _strip_cpp_comments(cpp_text)
    m = re.search(rf'\b{re.escape(symbol_name)}\s*(?:\[[^\]]*\])?\s*=\s*\{{', cleaned)
    if not m:
        return None
    body = _extract_brace_body(cleaned, m.end())
    if body is None:
        return None
    return set(re.findall(rf'\.{re.escape(field_name)}\s*=\s*"([^"]+)"', body))


def extract_documented_keys(markdown_text: str) -> set[str]:
    """Extract backticked keys from the first column of Markdown tables."""
    return set(_DOC_TABLE_KEY_RE.findall(markdown_text))


def _check_partition(
    scope: str,
    schema_props: dict,
    supported_keys: set[str],
    excluded_map: dict,
    deferred_map: dict,
    errors: list[str],
) -> None:
    schema_keys = set(schema_props.keys())
    excluded_keys = set(excluded_map.keys())
    deferred_keys = set(deferred_map.keys())

    for a_name, a_set, b_name, b_set in (
        ('supported', supported_keys, 'excluded', excluded_keys),
        ('supported', supported_keys, 'deferred', deferred_keys),
        ('excluded', excluded_keys, 'deferred', deferred_keys),
    ):
        overlap = sorted(a_set & b_set)
        if overlap:
            errors.append(f'{scope}: keys listed in both {a_name} and {b_name}: {overlap}')

    classified = supported_keys | excluded_keys | deferred_keys
    missing = sorted(schema_keys - classified)
    if missing:
        errors.append(
            f'{scope}: unclassified upstream schema keys (add to supported, excluded, or deferred): {missing}'
        )
    extra = sorted(classified - schema_keys)
    if extra:
        errors.append(f'{scope}: manifest lists keys absent from upstream schema snapshot: {extra}')

    for key, meta in sorted(excluded_map.items()):
        if not isinstance(meta, dict) or not str(meta.get('reason', '')).strip():
            errors.append(f'{scope}: excluded key {key!r} must declare a non-empty reason')
        if not isinstance(meta, dict) or not str(meta.get('boundary', '')).strip():
            errors.append(f'{scope}: excluded key {key!r} must declare a boundary reference (e.g. ADR-0008)')

    for key, meta in sorted(deferred_map.items()):
        if not isinstance(meta, dict) or not str(meta.get('issue', '')).strip():
            errors.append(f'{scope}: deferred key {key!r} must link a tracking issue')

    # ADR-0013 zero-legacy-debt invariant: top-level or nested properties marked
    # `deprecated: true` in the upstream schema must never be classified `supported`.
    for key in sorted(supported_keys & schema_keys):
        prop = schema_props.get(key)
        if isinstance(prop, dict) and prop.get('deprecated') is True:
            errors.append(
                f'{scope}: upstream deprecated key {key!r} must be excluded per ADR-0013 zero-legacy-debt rule'
            )


def _check_nested_object(
    scope: str,
    schema_obj: dict,
    manifest_obj: dict,
    cpp_text: str,
    errors: list[str],
    doc_keys_out: set[str],
) -> None:
    schema_props = schema_obj.get('properties', {})
    if not isinstance(schema_props, dict):
        errors.append(f'{scope}: expected object schema with properties')
        return

    supported_list = manifest_obj.get('supported', [])
    excluded_map = manifest_obj.get('excluded', {})
    deferred_map = manifest_obj.get('deferred', {})
    supported_keys = set(supported_list) if isinstance(supported_list, list) else set(supported_list.keys())

    _check_partition(scope, schema_props, supported_keys, excluded_map, deferred_map, errors)

    if manifest_obj.get('document_keys') is True:
        doc_keys_out.update(supported_keys)

    wire_struct = manifest_obj.get('wire_struct')
    if wire_struct:
        cpp_fields = extract_cpp_struct_fields(cpp_text, wire_struct)
        if cpp_fields is None:
            errors.append(f'{scope}: C++ wire struct `{wire_struct}` not found')
        else:
            missing_in_cpp = sorted(supported_keys - cpp_fields)
            extra_in_cpp = sorted(cpp_fields - supported_keys)
            if missing_in_cpp:
                errors.append(f'{scope}: `{wire_struct}` missing supported fields: {missing_in_cpp}')
            if extra_in_cpp:
                errors.append(f'{scope}: `{wire_struct}` has undeclared fields not in manifest: {extra_in_cpp}')

    excluded_symbol = manifest_obj.get('excluded_keys_symbol')
    if excluded_symbol:
        _check_cpp_key_set(
            scope,
            'excluded',
            excluded_symbol,
            extract_cpp_string_array(cpp_text, excluded_symbol),
            set(excluded_map.keys()),
            errors,
        )

    nested = manifest_obj.get('nested', {})
    if isinstance(nested, dict):
        for child_key, child_manifest in sorted(nested.items()):
            child_schema = schema_props.get(child_key, {})
            _check_nested_object(
                f'{scope}.{child_key}',
                child_schema,
                child_manifest,
                cpp_text,
                errors,
                doc_keys_out,
            )


def _check_cpp_key_set(
    scope: str,
    label: str,
    symbol: str,
    cpp_keys: set[str] | None,
    expected: set[str],
    errors: list[str],
) -> None:
    if cpp_keys is None:
        errors.append(f'{scope}: C++ {label} table `{symbol}` not found')
        return
    missing = sorted(expected - cpp_keys)
    extra = sorted(cpp_keys - expected)
    if missing:
        errors.append(f'{scope}: `{symbol}` missing {label} keys: {missing}')
    if extra:
        errors.append(f'{scope}: `{symbol}` has keys absent from manifest {label}: {extra}')


def check_schema_parity(
    schema_doc: dict,
    manifest_doc: dict,
    cpp_text: str,
    docs_text: str | None = None,
    *,
    scope: str = 'settings',
) -> list[str]:
    """Validate four-way parity for one pinned schema slice."""
    errors: list[str] = []

    schema_props = schema_doc.get('properties')
    if not isinstance(schema_props, dict):
        return [f'{scope}: upstream schema snapshot has no top-level properties object']

    supported_map = manifest_doc.get('supported', {})
    excluded_map = manifest_doc.get('excluded', {})
    deferred_map = manifest_doc.get('deferred', {})
    meta_keys = set(manifest_doc.get('meta_keys', []))

    if not isinstance(supported_map, dict) or not isinstance(excluded_map, dict) or not isinstance(deferred_map, dict):
        return [f'{scope}: manifest supported, excluded, and deferred must be JSON objects']

    supported_keys = set(supported_map.keys())
    _check_partition(scope, schema_props, supported_keys, excluded_map, deferred_map, errors)

    expected_wire = supported_keys - meta_keys

    # 1a. C++ top-level Wire Struct parity (supported minus meta_keys like `$schema`).
    wire_struct = manifest_doc.get('wire_struct')
    if wire_struct:
        cpp_fields = extract_cpp_struct_fields(cpp_text, wire_struct)
        if cpp_fields is None:
            errors.append(f'{scope}: C++ wire struct `{wire_struct}` not found')
        else:
            missing_in_cpp = sorted(expected_wire - cpp_fields)
            extra_in_cpp = sorted(cpp_fields - expected_wire)
            if missing_in_cpp:
                errors.append(f'{scope}: `{wire_struct}` missing supported fields: {missing_in_cpp}')
            if extra_in_cpp:
                errors.append(f'{scope}: `{wire_struct}` has fields absent from manifest supported: {extra_in_cpp}')

    # 1b. C++ constexpr supported-key table parity (for dotted/non-identifier keys like keybindings).
    supported_symbol = manifest_doc.get('supported_keys_symbol')
    if supported_symbol:
        supported_field = manifest_doc.get('supported_keys_field')
        cpp_supported = extract_cpp_record_field_strings(cpp_text, supported_symbol, supported_field)
        _check_cpp_key_set(scope, 'supported', supported_symbol, cpp_supported, expected_wire, errors)

    # 2. Nested Wire Structs parity (and opt-in nested key documentation tracking).
    nested_doc_keys: set[str] = set()
    for key, spec in sorted(supported_map.items()):
        if isinstance(spec, dict) and ('wire_struct' in spec or 'supported' in spec):
            _check_nested_object(
                f'{scope}.{key}',
                schema_props.get(key, {}),
                spec,
                cpp_text,
                errors,
                nested_doc_keys,
            )

    # 3a. C++ excluded-key table parity (powers silent interop vs typo warnings).
    excluded_symbol = manifest_doc.get('excluded_keys_symbol')
    if excluded_symbol:
        cpp_excluded = extract_cpp_string_array(cpp_text, excluded_symbol)
        _check_cpp_key_set(scope, 'excluded', excluded_symbol, cpp_excluded, set(excluded_map.keys()), errors)

    # 3b. C++ deferred-key table parity (valid upstream pi keys silently tolerated until implemented).
    deferred_symbol = manifest_doc.get('deferred_keys_symbol')
    if deferred_symbol:
        cpp_deferred = extract_cpp_string_array(cpp_text, deferred_symbol)
        _check_cpp_key_set(scope, 'deferred', deferred_symbol, cpp_deferred, set(deferred_map.keys()), errors)

    # 4. Reference documentation parity.
    if docs_text is not None:
        doc_keys = extract_documented_keys(docs_text)
        expected_docs = supported_keys | nested_doc_keys
        missing_docs = sorted(expected_docs - doc_keys)
        extra_docs = sorted(doc_keys - expected_docs)
        if missing_docs:
            errors.append(f'{scope}: reference doc missing supported keys: {missing_docs}')
        if extra_docs:
            errors.append(f'{scope}: reference doc lists keys not in manifest supported: {extra_docs}')

    return errors


def check_repo(repo_root: pathlib.Path = ROOT) -> list[str]:
    upstream_path = repo_root / 'spec' / 'pi' / 'upstream.json'
    if not upstream_path.is_file():
        return [f'missing upstream anchor manifest: {upstream_path}']

    try:
        upstream = json.loads(upstream_path.read_text(encoding='utf-8'))
    except json.JSONDecodeError as exc:
        return [f'{upstream_path}: invalid JSON: {exc}']

    errors: list[str] = []
    for req in ('upstream_repo', 'upstream_ref', 'upstream_commit', 'schemas'):
        if not upstream.get(req):
            errors.append(f'spec/pi/upstream.json: missing required field `{req}`')
    if errors:
        return errors

    pinned_ref = upstream['upstream_ref']
    for entry in upstream['schemas']:
        name = entry.get('name', '<unnamed>')
        snap_path = repo_root / entry['snapshot_path']
        parity_path = repo_root / entry['parity_path']
        wire_path = repo_root / entry['wire_source']
        docs_rel = entry.get('docs_path')
        docs_path = (repo_root / docs_rel) if docs_rel else None

        missing_files: list[str] = []
        for label, p in (
            ('snapshot', snap_path),
            ('parity manifest', parity_path),
            ('wire source', wire_path),
        ):
            if not p.is_file():
                missing_files.append(f'{name}: missing {label} file `{p.relative_to(repo_root)}`')
        if docs_path is not None and not docs_path.is_file():
            missing_files.append(f'{name}: missing docs file `{docs_path.relative_to(repo_root)}`')
        if missing_files:
            errors.extend(missing_files)
            continue

        schema_doc = json.loads(snap_path.read_text(encoding='utf-8'))
        manifest_doc = json.loads(parity_path.read_text(encoding='utf-8'))
        if manifest_doc.get('upstream_ref') != pinned_ref:
            errors.append(
                f'{name}: parity manifest upstream_ref {manifest_doc.get("upstream_ref")!r} '
                f'does not match spec/pi/upstream.json ref {pinned_ref!r}'
            )
        if manifest_doc.get('schema') != entry['snapshot_path']:
            errors.append(
                f'{name}: parity manifest schema {manifest_doc.get("schema")!r} '
                f'does not match snapshot_path {entry["snapshot_path"]!r}'
            )

        cpp_text = wire_path.read_text(encoding='utf-8')
        docs_text = docs_path.read_text(encoding='utf-8') if docs_path is not None else None
        errors.extend(check_schema_parity(schema_doc, manifest_doc, cpp_text, docs_text, scope=name))

    return errors


def main() -> int:
    errors = check_repo(ROOT)
    if errors:
        for err in errors:
            print(f'ERROR: [pi-parity] {err}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
