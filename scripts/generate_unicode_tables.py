#!/usr/bin/env python3
"""Generate compact 3-stage Unicode property and tolower tables for pike_tui.

Extracts the exact property subset used by pike_tui (charwidth, General_Category,
Grapheme_Cluster_Break boundclass, Indic_Conjunct_Break, and simple ToLower) from
a utf8proc source checkout (Unicode 18.0.0 / utf8proc v2.12.0), packing all
1,114,112 code points into ~24 KiB instead of utf8proc's ~336 KiB tables.
"""

from __future__ import annotations

from collections import defaultdict
import argparse
import pathlib
import struct
import subprocess
import tempfile

BASE85_ALPHABET = "".join(
    chr(c) for c in range(35, 122) if c not in (ord("?"), ord("\\"))
)
assert len(BASE85_ALPHABET) == 85
BASE85_DECODE = {ch: idx for idx, ch in enumerate(BASE85_ALPHABET)}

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


def rle_lz_compress(data: bytes) -> bytes:
    """Compress raw table bytes with RLE + 11-bit sliding-window backrefs.

    Token format:
      0x00..0x3F: copy (tag + 1) literal bytes (1..64)
      0x40..0x7E: repeat next byte ((tag - 0x40) + 3) times (3..65)
      0x7F:       extended RLE: repeat next byte (next2 + 66) times (66..321)
      0x80..0xFF: 2-byte backref (u16 = (tag << 8) | next):
                  copy (((u16 >> 11) & 0x0F) + 3) bytes (3..18)
                  from distance ((u16 & 0x07FF) + 1) (1..2048)
    """
    out = bytearray()
    lit = bytearray()
    index: dict[bytes, list[int]] = defaultdict(list)
    i = 0
    n = len(data)

    def flush_literals() -> None:
        p = 0
        while p < len(lit):
            chunk = lit[p : p + 64]
            out.append(len(chunk) - 1)
            out.extend(chunk)
            p += len(chunk)
        lit.clear()

    while i < n:
        run = 1
        while i + run < n and data[i + run] == data[i] and run < 321:
            run += 1

        best_len = 0
        best_dist = 0
        if i + 3 <= n:
            key = data[i : i + 3]
            for j in reversed(index[key][-128:]):
                dist = i - j
                if dist > 2048:
                    break
                length = 3
                while (
                    length < 18
                    and i + length < n
                    and data[j + length] == data[i + length]
                ):
                    length += 1
                if length > best_len:
                    best_len = length
                    best_dist = dist

        if run >= 3 and run >= best_len:
            flush_literals()
            if run <= 65:
                out.append(0x40 + (run - 3))
                out.append(data[i])
            else:
                out.append(0x7F)
                out.append(data[i])
                out.append(run - 66)
            for k in range(i, min(i + run, n - 2)):
                index[data[k : k + 3]].append(k)
            i += run
        elif best_len >= 3:
            flush_literals()
            code = 0x8000 | ((best_len - 3) << 11) | (best_dist - 1)
            out.append(code >> 8)
            out.append(code & 0xFF)
            for k in range(i, min(i + best_len, n - 2)):
                index[data[k : k + 3]].append(k)
            i += best_len
        else:
            if i + 3 <= n:
                index[data[i : i + 3]].append(i)
            lit.append(data[i])
            i += 1

    flush_literals()
    return bytes(out)


def base85_encode(data: bytes) -> str:
    padded = bytearray(data)
    while len(padded) % 4 != 0:
        padded.append(0)
    chars: list[str] = []
    for off in range(0, len(padded), 4):
        word = struct.unpack_from(">I", padded, off)[0]
        digits = [0] * 5
        for pos in range(4, -1, -1):
            digits[pos] = word % 85
            word //= 85
        chars.extend(BASE85_ALPHABET[d] for d in digits)
    return "".join(chars)


def verify_roundtrip(encoded: str, expected_raw: bytes) -> None:
    assert len(encoded) % 5 == 0
    stream = bytearray()
    for off in range(0, len(encoded), 5):
        word = 0
        for ch in encoded[off : off + 5]:
            word = word * 85 + BASE85_DECODE[ch]
        stream.extend(struct.pack(">I", word))

    decoded = bytearray()
    src_pos = 0
    while len(decoded) < len(expected_raw):
        tag = stream[src_pos]
        src_pos += 1
        if tag < 0x40:
            count = tag + 1
            decoded.extend(stream[src_pos : src_pos + count])
            src_pos += count
        elif tag < 0x7F:
            count = (tag - 0x40) + 3
            val = stream[src_pos]
            src_pos += 1
            decoded.extend([val] * count)
        elif tag == 0x7F:
            val = stream[src_pos]
            count = stream[src_pos + 1] + 66
            src_pos += 2
            decoded.extend([val] * count)
        else:
            code = (tag << 8) | stream[src_pos]
            src_pos += 1
            length = ((code >> 11) & 0x0F) + 3
            dist = (code & 0x07FF) + 1
            for _ in range(length):
                decoded.append(decoded[-dist])
    assert bytes(decoded) == expected_raw, "RLE+Base85 roundtrip mismatch"


def encode_and_format(raw: bytes, line_width: int = 74) -> tuple[str, int]:
    compressed = rle_lz_compress(raw)
    encoded = base85_encode(compressed)
    verify_roundtrip(encoded, raw)
    formatted = "\n".join(
        f'    "{encoded[i : i + line_width]}"'
        for i in range(0, len(encoded), line_width)
    )
    return formatted, len(compressed)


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

    packed_runs: list[tuple[int, int]] = []
    for start, count, step, delta in runs:
        # Pack start (21 bits) | step2_flag (1 bit at bit 21) | count (8 bits at bits 22..29)
        assert start < (1 << 21)
        step_bit = 1 if step == 2 else 0
        packed_meta = start | (step_bit << 21) | (count << 22)
        packed_runs.append((packed_meta, delta))

    # Pack each lookup array as byte planes so RLE+backrefs exploit high-byte
    # uniformity while each C++23 consteval array stays well within compiler
    # constexpr step limits and materializes byte-identical .rodata arrays.
    palette_raw = bytes(v & 0xFF for v in palette) + bytes(
        (v >> 8) & 0xFF for v in palette
    )
    stage1_raw = bytes(top)
    stage2_raw = bytes(v & 0xFF for v in mid_values) + bytes(
        (v >> 8) & 0xFF for v in mid_values
    )
    stage3_raw = bytes(leaf_values)
    runs_raw = b"".join(
        bytes((meta >> sh) & 0xFF for meta, _ in packed_runs)
        for sh in (0, 8, 16, 24)
    ) + b"".join(
        bytes(((delta & 0xFFFFFFFF) >> sh) & 0xFF for _, delta in packed_runs)
        for sh in (0, 8, 16, 24)
    )

    total_bytes = (
        len(palette_raw)
        + len(stage1_raw)
        + len(stage2_raw)
        + len(stage3_raw)
        + len(runs_raw)
    )

    pal_str, pal_c = encode_and_format(palette_raw)
    s1_str, s1_c = encode_and_format(stage1_raw)
    s2_str, s2_c = encode_and_format(stage2_raw)
    s3_str, s3_c = encode_and_format(stage3_raw)
    runs_str, runs_c = encode_and_format(runs_raw)
    total_compressed = pal_c + s1_c + s2_c + s3_c + runs_c

    out_src = f"""// Generated by scripts/generate_unicode_tables.py from utf8proc v2.12.0
// (Unicode 18.0.0). Do not edit by hand.
// Total table size: {total_bytes} bytes ({len(palette)} unique property tuples,
// {len(top)} top, {len(mid_blocks)} mid blocks, {len(leaf_blocks)} leaf blocks,
// {len(packed_runs)} tolower runs), compressed to {total_compressed} bytes (Base85).

#include "Unicode.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace pike::tui::unicode_detail {{
namespace {{

consteval std::uint32_t Base85Digit(char ch) {{
  const auto u = static_cast<unsigned char>(ch);
  return static_cast<std::uint32_t>(u - '#' -
                                    (u > '\\\\' ? 2U : (u > '?' ? 1U : 0U)));
}}

struct Base85Reader {{
  const char* src{{nullptr}};
  std::uint32_t word{{0}};
  std::uint32_t avail{{0}};

  consteval std::uint8_t Next() {{
    if (avail == 0U) {{
      std::uint32_t value = 0U;
      for (std::size_t i = 0; i < 5U; ++i) {{
        value = value * 85U + Base85Digit(src[i]);
      }}
      src += 5;
      word = value;
      avail = 4U;
    }}
    --avail;
    return static_cast<std::uint8_t>((word >> (avail * 8U)) & 0xFFU);
  }}
}};

template <std::size_t N>
consteval std::array<std::uint8_t, N> DecodeBytes(std::string_view encoded) {{
  std::array<std::uint8_t, N> out{{}};
  std::uint8_t* dst = out.data();
  const std::span<const char> chars{{encoded}};
  Base85Reader reader{{.src = chars.data()}};
  std::size_t pos = 0;
  while (pos < N) {{
    const std::uint8_t tag = reader.Next();
    if (tag < 0x40U) {{
      for (std::size_t i = 0, n = static_cast<std::size_t>(tag) + 1U; i < n;
           ++i) {{
        dst[pos++] = reader.Next();
      }}
    }} else if (tag < 0x80U) {{
      const std::uint8_t value = reader.Next();
      const std::size_t n =
          tag == 0x7FU ? static_cast<std::size_t>(reader.Next()) + 66U
                       : static_cast<std::size_t>(tag - 0x40U) + 3U;
      for (std::size_t i = 0; i < n; ++i) {{
        dst[pos++] = value;
      }}
    }} else {{
      const std::uint32_t code =
          (static_cast<std::uint32_t>(tag) << 8U) | reader.Next();
      const std::size_t length =
          static_cast<std::size_t>((code >> 11U) & 0x0FU) + 3U;
      const std::size_t dist = static_cast<std::size_t>(code & 0x07FFU) + 1U;
      for (std::size_t i = 0; i < length; ++i) {{
        dst[pos] = dst[pos - dist];
        ++pos;
      }}
    }}
  }}
  return out;
}}

template <std::size_t N>
consteval std::array<std::uint16_t, N> DecodeU16Planes(
    std::string_view encoded) {{
  const auto raw = DecodeBytes<N * 2U>(encoded);
  const std::uint8_t* p = raw.data();
  std::array<std::uint16_t, N> out{{}};
  std::uint16_t* dst = out.data();
  for (std::size_t i = 0; i < N; ++i) {{
    dst[i] = static_cast<std::uint16_t>(
        static_cast<std::uint32_t>(p[i]) |
        (static_cast<std::uint32_t>(p[N + i]) << 8U));
  }}
  return out;
}}

template <std::size_t N>
consteval std::array<ToLowerRun, N> DecodeToLowerRuns(
    std::string_view encoded) {{
  const auto raw = DecodeBytes<N * 8U>(encoded);
  const std::uint8_t* p = raw.data();
  auto read_u32 = [p](std::size_t base, std::size_t i) consteval {{
    return static_cast<std::uint32_t>(p[base + i]) |
           (static_cast<std::uint32_t>(p[base + N + i]) << 8U) |
           (static_cast<std::uint32_t>(p[base + (N * 2U) + i]) << 16U) |
           (static_cast<std::uint32_t>(p[base + (N * 3U) + i]) << 24U);
  }};
  std::array<ToLowerRun, N> out{{}};
  ToLowerRun* dst = out.data();
  for (std::size_t i = 0; i < N; ++i) {{
    dst[i] = ToLowerRun{{
        .meta = read_u32(0U, i),
        .delta = std::bit_cast<std::int32_t>(read_u32(N * 4U, i)),
    }};
  }}
  return out;
}}

// Bit layout of each palette entry (uint16_t):
//   bits  0..1 : charwidth (0..2)
//   bits  2..6 : UnicodeCategory (0..29)
//   bits  7..11: boundclass (0..17)
//   bits 12..13: indic_conjunct_break (0..3)
constexpr auto kPalette = DecodeU16Planes<{len(palette)}>(
{pal_str});

constexpr auto kStage1 = DecodeBytes<{len(top)}>(
{s1_str});

constexpr auto kStage2 = DecodeU16Planes<{len(mid_values)}>(
{s2_str});

constexpr auto kStage3 = DecodeBytes<{len(leaf_values)}>(
{s3_str});

constexpr auto kToLowerRuns = DecodeToLowerRuns<{len(packed_runs)}>(
{runs_str});

}}  // namespace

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
    print(
        f"Wrote {args.output} ({total_bytes:,} bytes of static tables, "
        f"{total_compressed:,} bytes compressed)"
    )


if __name__ == "__main__":
    main()
