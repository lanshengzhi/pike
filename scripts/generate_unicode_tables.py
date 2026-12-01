#!/usr/bin/env python3
"""Generate compact 3-stage Unicode property and tolower tables for pike_tui.

Extracts the exact property subset used by pike_tui (charwidth, General_Category,
Grapheme_Cluster_Break boundclass, Indic_Conjunct_Break, and simple ToLower) from
a utf8proc source checkout (Unicode 18.0.0 / utf8proc v2.12.0), packing all
1,114,112 code points into ~24 KiB instead of utf8proc's ~336 KiB tables.
"""

from __future__ import annotations

import argparse
import pathlib
import struct
import subprocess
import tempfile

EXTRACTOR_C = r"""
#include "utf8proc.h"
#include <stdio.h>
int main(void) {
  for (utf8proc_int32_t cp = 0; cp < 0x110000; ++cp) {
    const utf8proc_property_t *p = utf8proc_get_property(cp);
    utf8proc_int32_t lo = utf8proc_tolower(cp);
    unsigned char buf[4] = {
      (unsigned char)p->charwidth,
      (unsigned char)p->category,
      (unsigned char)p->boundclass,
      (unsigned char)p->indic_conjunct_break,
    };
    int delta = lo - cp;
    fwrite(buf, 1, 4, stdout);
    fwrite(&delta, sizeof(int), 1, stdout);
  }
  return 0;
}
"""


def format_array(values: list[int], per_line: int, fmt: str) -> str:
    lines: list[str] = []
    for i in range(0, len(values), per_line):
        chunk = ", ".join(fmt.format(v) for v in values[i : i + per_line])
        lines.append(f"    {chunk},")
    return "\n".join(lines)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--utf8proc-src",
        type=pathlib.Path,
        default=pathlib.Path.home() / ".cache/pike-fetchcontent/utf8proc-src",
        help="Path to utf8proc source directory containing utf8proc.h and utf8proc.c",
    )
    parser.add_argument(
        "--output",
        type=pathlib.Path,
        default=pathlib.Path(__file__).resolve().parent.parent
        / "src/tui/UnicodeTables.cpp",
        help="Output C++ source path",
    )
    args = parser.parse_args()

    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = pathlib.Path(tmp)
        ext_c = tmp_path / "extract.c"
        ext_bin = tmp_path / "extract"
        ext_c.write_text(EXTRACTOR_C, encoding="utf-8")
        subprocess.run(
            [
                "cc",
                "-O2",
                f"-I{args.utf8proc_src}",
                str(ext_c),
                str(args.utf8proc_src / "utf8proc.c"),
                "-o",
                str(ext_bin),
            ],
            check=True,
        )
        raw = subprocess.check_output([str(ext_bin)])

    n_cp = 0x110000
    assert len(raw) == n_cp * 8

    props: list[int] = []
    lowers: list[tuple[int, int]] = []
    for cp in range(n_cp):
        cw, cat, bc, icb, delta = struct.unpack_from("<BBBBi", raw, cp * 8)
        assert 0 <= cw <= 3
        assert 0 <= cat <= 31
        assert 0 <= bc <= 31
        assert 0 <= icb <= 3
        packed = cw | (cat << 2) | (bc << 7) | (icb << 12)
        props.append(packed)
        if delta != 0:
            lowers.append((cp, delta))

    palette = sorted(set(props))
    assert len(palette) <= 256, f"palette too large: {len(palette)}"
    p2idx = {p: i for i, p in enumerate(palette)}
    idxs = [p2idx[p] for p in props]

    leaf_size = 16
    mid_size = 32

    leaf_map: dict[tuple[int, ...], int] = {}
    leaf_blocks: list[tuple[int, ...]] = []
    mid_flat: list[int] = []
    for off in range(0, n_cp, leaf_size):
        blk = tuple(idxs[off : off + leaf_size])
        idx = leaf_map.get(blk)
        if idx is None:
            idx = len(leaf_blocks)
            leaf_map[blk] = idx
            leaf_blocks.append(blk)
        mid_flat.append(idx)

    mid_map: dict[tuple[int, ...], int] = {}
    mid_blocks: list[tuple[int, ...]] = []
    top: list[int] = []
    for off in range(0, len(mid_flat), mid_size):
        blk = tuple(mid_flat[off : off + mid_size])
        idx = mid_map.get(blk)
        if idx is None:
            idx = len(mid_blocks)
            mid_map[blk] = idx
            mid_blocks.append(blk)
        top.append(idx)

    assert len(mid_blocks) <= 256, f"mid blocks exceed uint8: {len(mid_blocks)}"
    assert len(leaf_blocks) <= 65536

    # Compress tolower into sorted runs: (start, count, step in {1,2}, delta)
    runs: list[tuple[int, int, int, int]] = []
    i = 0
    while i < len(lowers):
        cp, delta = lowers[i]
        j = i + 1
        while (
            j < len(lowers)
            and lowers[j][0] == lowers[j - 1][0] + 1
            and lowers[j][1] == delta
        ):
            j += 1
        if j - i >= 2:
            runs.append((cp, j - i, 1, delta))
            i = j
            continue
        if delta == 1:
            j = i + 1
            while (
                j < len(lowers)
                and lowers[j][0] == lowers[j - 1][0] + 2
                and lowers[j][1] == 1
            ):
                j += 1
            if j - i >= 2:
                runs.append((cp, j - i, 2, 1))
                i = j
                continue
        runs.append((cp, 1, 1, delta))
        i += 1

    max_abs_delta = max(abs(r[3]) for r in runs)
    max_count = max(r[1] for r in runs)
    assert max_abs_delta < (1 << 21), f"delta overflow: {max_abs_delta}"
    assert max_count <= 255, f"count overflow: {max_count}"

    mid_values = [v for blk in mid_blocks for v in blk]
    leaf_values = [v for blk in leaf_blocks for v in blk]

    run_lines = []
    for start, count, step, delta in runs:
        # Pack start (21 bits) | step2_flag (1 bit at bit 21) | count (8 bits at bits 22..29)
        assert start < (1 << 21)
        step_bit = 1 if step == 2 else 0
        packed_meta = start | (step_bit << 21) | (count << 22)
        run_lines.append(f"    {{0x{packed_meta:08x}U, {delta}}},")

    total_bytes = (
        len(palette) * 2
        + len(top)
        + len(mid_values) * 2
        + len(leaf_values)
        + len(runs) * 8
    )

    out_src = f"""// Generated by scripts/generate_unicode_tables.py from utf8proc v2.12.0
// (Unicode 18.0.0). Do not edit by hand.
// Total table size: {total_bytes} bytes ({len(palette)} unique property tuples,
// {len(top)} top, {len(mid_blocks)} mid blocks, {len(leaf_blocks)} leaf blocks,
// {len(runs)} tolower runs).

#include "Unicode.hpp"

#include <array>
#include <cstdint>
#include <span>

namespace pike::tui::unicode_detail {{

// Bit layout of each palette entry (uint16_t):
//   bits  0..1 : charwidth (0..2)
//   bits  2..6 : UnicodeCategory (0..29)
//   bits  7..11: boundclass (0..17)
//   bits 12..13: indic_conjunct_break (0..3)
inline constexpr std::array<std::uint16_t, {len(palette)}> kPalette = {{
{format_array(palette, 12, "0x{:04x}U")}
}};

inline constexpr std::array<std::uint8_t, {len(top)}> kStage1 = {{
{format_array(top, 16, "{:d}U")}
}};

inline constexpr std::array<std::uint16_t, {len(mid_values)}> kStage2 = {{
{format_array(mid_values, 16, "{:d}U")}
}};

inline constexpr std::array<std::uint8_t, {len(leaf_values)}> kStage3 = {{
{format_array(leaf_values, 16, "{:d}U")}
}};

inline constexpr std::array<ToLowerRun, {len(runs)}> kToLowerRuns = {{{{
{chr(10).join(run_lines)}
}}}};

std::uint16_t LookupPackedProperty(std::int32_t cp) noexcept {{
  if (cp < 0 || cp >= 0x110000) {{
    return kPalette[0];
  }}
  const auto u = static_cast<std::uint32_t>(cp);
  const std::uint32_t s1 = kStage1[u >> 9U];
  const std::uint32_t s2 = kStage2[(s1 << 5U) | ((u >> 4U) & 0x1FU)];
  const std::uint32_t p = kStage3[(s2 << 4U) | (u & 0x0FU)];
  return kPalette[p];
}}

std::span<const ToLowerRun> GetToLowerRuns() noexcept {{
  return kToLowerRuns;
}}

}}  // namespace pike::tui::unicode_detail
"""
    args.output.write_text(out_src, encoding="utf-8")
    print(f"Wrote {args.output} ({total_bytes:,} bytes of static tables)")


if __name__ == "__main__":
    main()
