# ADR-0012: Process-isolated QuickJS codemode sandbox

- Status: accepted
- Date: 2026-12-05

## Context

Script Execution orchestrates existing Tool Pipeline calls from a fresh,
process-isolated QuickJS worker. Nested `tools.read` originally returned the
same human-formatted text as a direct `read` call. Scripts therefore had to
remove line-number prefixes, parse headers and continuation footers, and probe
directory entry suffixes before they could aggregate multiple files.

The structured result must not create a second filesystem path. It uses the
same path resolution, Read Projection, Read Budget, Read Cursor, and error
behavior as the top-level `read` tool. The sandbox still has no direct
filesystem access.

## Decision

Nested `tools.read` accepts an optional `structured` boolean. The flag is
included only in the nested Tool Schema and nested argument validation; the
top-level `read` schema and calls continue to reject it.

With `structured` omitted or false, nested `tools.read` resolves to the legacy
formatted string. With `structured: true`, a successful text-file or directory
Read Projection resolves to JSON data with this TypeScript shape:

```ts
type NestedReadResult = {
  path: string;
  kind: "file" | "directory";
  total_lines?: number;
  total_entries?: number;
  lines?: string[];
  start_line?: number;
  start_entry?: number;
  next_offset?: number;
  truncated: boolean;
  entries?: Array<{ name: string; is_dir: boolean }>;
};
```

For files, `lines` contains the decoded line payloads without `N→` prefixes,
headers, footers, or added newlines. `start_line` is the first returned 1-based
line number, or zero when the page has no lines. `total_lines` is omitted when
the Read Budget stops before the total is known. `truncated` reports omitted
content, including a line shortened by the per-line soft cap.

For directories, `entries` contains raw names without the legacy `/` suffix;
`is_dir` carries that type bit explicitly. `start_entry` and `total_entries`
use directory-entry units rather than overloading the file line fields.

`next_offset` is present exactly when the Page Stop supplies a continuation
Read Cursor. Passing it as the next call's `offset` resumes the page with the
same units. Errors remain rejected tool calls; they are not converted into
result objects.

## Consequences

A script can recursively enumerate directories and aggregate raw file lines in
one or two codemode calls without parsing presentation text. Each page remains
bounded by the existing Read Budget, and worker output remains bounded by the
existing Script Execution and IPC limits. The always-sent codemode declaration
uses a compact union of the legacy string and this common object shape to keep
prompt overhead small.
