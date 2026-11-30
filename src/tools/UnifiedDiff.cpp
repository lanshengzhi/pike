#include "UnifiedDiff.hpp"

#include "ReadInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools::detail {

namespace {

constexpr std::size_t kWindowSlackLines = 64;
constexpr std::ptrdiff_t kRegionStepsMin = 64;
constexpr std::ptrdiff_t kRegionStepsMax = 1024;

struct DiffSide {
  std::string_view data{};
  std::vector<std::uint32_t> offsets{};
  std::vector<std::uint32_t> hashes{};
  std::size_t count{0};

  [[nodiscard]] std::string_view Line(std::size_t i) const noexcept {
    return data.substr(offsets[i], offsets[i + 1] - offsets[i]);
  }
};

std::size_t CountRegionLines(std::string_view data) noexcept {
  std::size_t count = 0;
  for (const char ch : data) {
    if (ch == '\n') {
      ++count;
    }
  }
  if (!data.empty() && data.back() != '\n') {
    ++count;
  }
  return count;
}

DiffSide BuildSide(std::string_view data) {
  DiffSide side;
  side.data = data;

  const std::size_t count = CountRegionLines(data);

  side.count = count;
  side.offsets.resize(count + 1, 0);
  side.hashes.resize(count + 1, 0);

  std::size_t at = 1;
  side.offsets[0] = 0;
  for (std::size_t i = 0; i + 1 < data.size(); ++i) {
    if (data[i] == '\n') {
      side.offsets[at++] = static_cast<std::uint32_t>(i + 1);
    }
  }
  side.offsets[count] = static_cast<std::uint32_t>(data.size());

  for (std::size_t l = 0; l < count; ++l) {
    std::uint32_t hash = 2166136261u;  // FNV-1a
    for (std::uint32_t i = side.offsets[l]; i < side.offsets[l + 1]; ++i) {
      hash ^= static_cast<unsigned char>(data[i]);
      hash *= 16777619u;
    }
    side.hashes[l] = hash;
  }
  return side;
}

bool LinesEqual(const DiffSide& x, std::size_t i, const DiffSide& y,
                std::size_t j) noexcept {
  if (x.hashes[i] != y.hashes[j]) {
    return false;
  }
  return x.Line(i) == y.Line(j);
}

bool LineIsBlank(const DiffSide& side, std::size_t i) noexcept {
  for (const char c : side.Line(i)) {
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
      return false;
    }
  }
  return true;
}

struct DiffWindow {
  std::size_t lo{0};
  std::size_t a_hi{0};
  std::size_t b_hi{0};
  std::size_t base{0};
};

DiffWindow FindWindow(std::string_view a, std::string_view b) {
  DiffWindow w;
  const std::size_t common = std::min(a.size(), b.size());
  std::size_t prefix = 0;
  while (prefix < common && a[prefix] == b[prefix]) {
    ++prefix;
  }

  std::size_t lo = prefix;
  while (lo > 0 && a[lo - 1] != '\n') {
    --lo;
  }
  for (std::size_t i = 0; i < kWindowSlackLines && lo > 0; ++i) {
    --lo;
    while (lo > 0 && a[lo - 1] != '\n') {
      --lo;
    }
  }
  w.lo = lo;
  for (std::size_t pos = 0; pos < lo; ++pos) {
    if (a[pos] == '\n') {
      ++w.base;
    }
  }

  std::size_t suffix = 0;
  const std::size_t suffix_max = common - lo;
  while (suffix < suffix_max &&
         a[a.size() - 1 - suffix] == b[b.size() - 1 - suffix]) {
    ++suffix;
  }
  const std::size_t nl =
      suffix > 0 ? a.find('\n', a.size() - suffix) : std::string_view::npos;
  if (nl == std::string_view::npos) {
    w.a_hi = a.size();
    w.b_hi = b.size();
    return w;
  }

  std::size_t hi = nl + 1;
  for (std::size_t i = 0; i < kWindowSlackLines && hi < a.size(); ++i) {
    const std::size_t end = a.find('\n', hi);
    hi = end == std::string_view::npos ? a.size() : end + 1;
  }
  w.a_hi = hi;
  w.b_hi = b.size() - (a.size() - hi);
  return w;
}

struct DiffContext {
  const DiffSide* a{nullptr};
  const DiffSide* b{nullptr};
  std::vector<std::uint8_t> a_changed{};
  std::vector<std::uint8_t> b_changed{};
  std::vector<std::ptrdiff_t> kvf{};
  std::vector<std::ptrdiff_t> kvb{};
  std::ptrdiff_t kv_off{kRegionStepsMax + 1};
  std::size_t work{0};

  [[nodiscard]] std::ptrdiff_t& Kvf(std::ptrdiff_t k) noexcept {
    return kvf[static_cast<std::size_t>(kv_off + k)];
  }
  [[nodiscard]] std::ptrdiff_t& Kvb(std::ptrdiff_t k) noexcept {
    return kvb[static_cast<std::size_t>(kv_off + k)];
  }

  bool Equal(std::size_t ai, std::size_t bi) noexcept {
    if (work == 0) {
      return false;
    }
    --work;
    return LinesEqual(*a, ai, *b, bi);
  }

  bool EqualRev(std::size_t a_hi, std::size_t b_hi, std::ptrdiff_t x,
                std::ptrdiff_t y) noexcept {
    return Equal(a_hi - 1 - static_cast<std::size_t>(x),
                 b_hi - 1 - static_cast<std::size_t>(y));
  }
};

struct SplitPoint {
  std::size_t a{0};
  std::size_t b{0};
};

SplitPoint ClampSplit(std::size_t a_lo, std::size_t b_lo, std::ptrdiff_t n,
                      std::ptrdiff_t m, std::ptrdiff_t x,
                      std::ptrdiff_t y) noexcept {
  x = std::clamp<std::ptrdiff_t>(x, 0, n);
  y = std::clamp<std::ptrdiff_t>(y, 0, m);
  return SplitPoint{
      .a = a_lo + static_cast<std::size_t>(x),
      .b = b_lo + static_cast<std::size_t>(y),
  };
}

struct MyersBounds {
  std::size_t a_lo{0};
  std::size_t a_hi{0};
  std::size_t b_lo{0};
  std::size_t b_hi{0};
  std::ptrdiff_t n{0};
  std::ptrdiff_t m{0};
  std::ptrdiff_t delta{0};
  bool odd{false};
};

struct BestReach {
  std::ptrdiff_t score{-1};
  std::ptrdiff_t x{0};
  std::ptrdiff_t y{0};
};

bool StepForward(DiffContext& ctx, const MyersBounds& bounds, std::ptrdiff_t d,
                 BestReach& best, SplitPoint& split_out) noexcept {
  for (std::ptrdiff_t k = -d; k <= d; k += 2) {
    std::ptrdiff_t x = 0;
    if (k == -d || (k != d && ctx.Kvf(k - 1) < ctx.Kvf(k + 1))) {
      x = ctx.Kvf(k + 1);
    } else {
      x = ctx.Kvf(k - 1) + 1;
    }
    std::ptrdiff_t y = x - k;
    while (x < bounds.n && y < bounds.m &&
           ctx.Equal(bounds.a_lo + static_cast<std::size_t>(x),
                     bounds.b_lo + static_cast<std::size_t>(y))) {
      ++x;
      ++y;
    }
    ctx.Kvf(k) = x;
    if (x <= bounds.n && y <= bounds.m && x + y > best.score) {
      best.score = x + y;
      best.x = x;
      best.y = y;
    }
    const std::ptrdiff_t kr = bounds.delta - k;
    if (bounds.odd && kr >= -(d - 1) && kr <= d - 1 &&
        x >= bounds.n - ctx.Kvb(kr)) {
      split_out =
          ClampSplit(bounds.a_lo, bounds.b_lo, bounds.n, bounds.m, x, y);
      return true;
    }
  }
  return false;
}

bool StepBackward(DiffContext& ctx, const MyersBounds& bounds, std::ptrdiff_t d,
                  SplitPoint& split_out) noexcept {
  for (std::ptrdiff_t k = -d; k <= d; k += 2) {
    std::ptrdiff_t x = 0;
    if (k == -d || (k != d && ctx.Kvb(k - 1) < ctx.Kvb(k + 1))) {
      x = ctx.Kvb(k + 1);
    } else {
      x = ctx.Kvb(k - 1) + 1;
    }
    std::ptrdiff_t y = x - k;
    while (x < bounds.n && y < bounds.m &&
           ctx.EqualRev(bounds.a_hi, bounds.b_hi, x, y)) {
      ++x;
      ++y;
    }
    ctx.Kvb(k) = x;
    const std::ptrdiff_t kf = bounds.delta - k;
    if (!bounds.odd && kf >= -d && kf <= d && ctx.Kvf(kf) >= bounds.n - x) {
      split_out = ClampSplit(bounds.a_lo, bounds.b_lo, bounds.n, bounds.m,
                             bounds.n - x, bounds.m - y);
      return true;
    }
  }
  return false;
}

SplitPoint MyersSplit(DiffContext& ctx, std::size_t a_lo, std::size_t a_hi,
                      std::size_t b_lo, std::size_t b_hi) noexcept {
  const auto n = static_cast<std::ptrdiff_t>(a_hi - a_lo);
  const auto m = static_cast<std::ptrdiff_t>(b_hi - b_lo);
  const MyersBounds bounds{
      .a_lo = a_lo,
      .a_hi = a_hi,
      .b_lo = b_lo,
      .b_hi = b_hi,
      .n = n,
      .m = m,
      .delta = n - m,
      .odd = ((n - m) & 1) != 0,
  };

  std::ptrdiff_t budget = kRegionStepsMin;
  while (budget < kRegionStepsMax && budget * budget < n + m) {
    budget *= 2;
  }
  budget = std::min<std::ptrdiff_t>(budget, (n + m) / 2 + 1);

  BestReach best;
  ctx.Kvf(1) = 0;
  ctx.Kvb(1) = 0;

  SplitPoint split;
  for (std::ptrdiff_t d = 0; d <= budget && ctx.work > 0; ++d) {
    if (StepForward(ctx, bounds, d, best, split)) {
      return split;
    }
    if (StepBackward(ctx, bounds, d, split)) {
      return split;
    }
  }
  return ClampSplit(a_lo, b_lo, n, m, best.x, best.y);
}

void DiffRegion(DiffContext& ctx, std::size_t a_lo, std::size_t a_hi,
                std::size_t b_lo, std::size_t b_hi) noexcept {
  for (;;) {
    while (a_lo < a_hi && b_lo < b_hi && ctx.Equal(a_lo, b_lo)) {
      ++a_lo;
      ++b_lo;
    }
    while (a_hi > a_lo && b_hi > b_lo && ctx.Equal(a_hi - 1, b_hi - 1)) {
      --a_hi;
      --b_hi;
    }
    if (a_lo == a_hi) {
      std::fill(ctx.b_changed.begin() + static_cast<std::ptrdiff_t>(b_lo),
                ctx.b_changed.begin() + static_cast<std::ptrdiff_t>(b_hi), 1);
      return;
    }
    if (b_lo == b_hi) {
      std::fill(ctx.a_changed.begin() + static_cast<std::ptrdiff_t>(a_lo),
                ctx.a_changed.begin() + static_cast<std::ptrdiff_t>(a_hi), 1);
      return;
    }

    SplitPoint split;
    bool degenerate = true;
    if (ctx.work > 0) {
      split = MyersSplit(ctx, a_lo, a_hi, b_lo, b_hi);
      degenerate = (split.a == a_lo && split.b == b_lo) ||
                   (split.a == a_hi && split.b == b_hi);
    }
    if (degenerate) {
      std::fill(ctx.a_changed.begin() + static_cast<std::ptrdiff_t>(a_lo),
                ctx.a_changed.begin() + static_cast<std::ptrdiff_t>(a_hi), 1);
      std::fill(ctx.b_changed.begin() + static_cast<std::ptrdiff_t>(b_lo),
                ctx.b_changed.begin() + static_cast<std::ptrdiff_t>(b_hi), 1);
      return;
    }

    if ((split.a - a_lo) + (split.b - b_lo) <=
        (a_hi - split.a) + (b_hi - split.b)) {
      DiffRegion(ctx, a_lo, split.a, b_lo, split.b);
      a_lo = split.a;
      b_lo = split.b;
    } else {
      DiffRegion(ctx, split.a, a_hi, split.b, b_hi);
      a_hi = split.a;
      b_hi = split.b;
    }
  }
}

int RunScore(const DiffSide& side, std::size_t start,
             std::size_t end) noexcept {
  int score = 0;
  if (start == 0 || LineIsBlank(side, start - 1)) {
    score += 2;
  }
  if (end == side.count || LineIsBlank(side, end - 1)) {
    score += 1;
  }
  return score;
}

void SlideRuns(const DiffSide& side,
               std::vector<std::uint8_t>& changed) noexcept {
  const std::size_t count = side.count;
  std::size_t scan = 0;
  while (scan < count) {
    if (changed[scan] == 0) {
      ++scan;
      continue;
    }
    const std::size_t start = scan;
    std::size_t end = start;
    while (end < count && changed[end] != 0) {
      ++end;
    }
    const std::size_t run = end - start;

    std::size_t lo = start;
    while (lo > 0 && changed[lo - 1] == 0 &&
           LinesEqual(side, lo - 1, side, lo + run - 1)) {
      --lo;
    }
    std::size_t hi = start;
    while (hi + run < count && changed[hi + run] == 0 &&
           LinesEqual(side, hi, side, hi + run)) {
      ++hi;
    }

    std::size_t best = lo;
    int best_score = -1;
    for (std::size_t pos = lo; pos <= hi; ++pos) {
      const int score = RunScore(side, pos, pos + run);
      if (score >= best_score) {
        best_score = score;
        best = pos;
      }
    }
    if (best != start) {
      std::fill(changed.begin() + static_cast<std::ptrdiff_t>(start),
                changed.begin() + static_cast<std::ptrdiff_t>(start + run), 0);
      std::fill(changed.begin() + static_cast<std::ptrdiff_t>(best),
                changed.begin() + static_cast<std::ptrdiff_t>(best + run), 1);
    }
    scan = std::max(best, start) + run;
  }
}

struct ChangeSpan {
  std::size_t a_start{0};
  std::size_t a_lines{0};
  std::size_t b_start{0};
  std::size_t b_lines{0};
};

std::vector<ChangeSpan> CollectChanges(
    std::size_t n, std::size_t m, const std::vector<std::uint8_t>& a_changed,
    const std::vector<std::uint8_t>& b_changed) {
  std::vector<ChangeSpan> changes;
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < n || j < m) {
    if ((i < n && a_changed[i] != 0) || (j < m && b_changed[j] != 0)) {
      ChangeSpan c;
      c.a_start = i;
      c.b_start = j;
      while (i < n && a_changed[i] != 0) {
        ++i;
      }
      while (j < m && b_changed[j] != 0) {
        ++j;
      }
      c.a_lines = i - c.a_start;
      c.b_lines = j - c.b_start;
      changes.push_back(c);
    } else {
      ++i;
      ++j;
    }
  }
  return changes;
}

void AppendDiffLine(std::string& out, char marker, std::string_view line) {
  out.push_back(marker);
  out.append(line.data(), line.size());
  if (line.empty() || line.back() != '\n') {
    out += "\n\\ No newline at end of file\n";
  }
}

void AppendRange(std::string& out, std::size_t start, std::size_t count) {
  if (count == 1) {
    out += std::to_string(start + 1);
  } else {
    out += std::to_string(count > 0 ? start + 1 : start);
    out.push_back(',');
    out += std::to_string(count);
  }
}

void AppendHunks(std::string& out, const DiffSide& a, const DiffSide& b,
                 const std::vector<ChangeSpan>& changes, std::size_t base,
                 std::size_t context_lines) {
  std::size_t group = 0;
  while (group < changes.size()) {
    std::size_t last = group;
    while (last + 1 < changes.size() &&
           changes[last + 1].a_start -
                   (changes[last].a_start + changes[last].a_lines) <=
               2 * context_lines) {
      ++last;
    }

    const std::size_t a_end = changes[last].a_start + changes[last].a_lines;
    const std::size_t b_end = changes[last].b_start + changes[last].b_lines;
    const std::size_t a_lo = changes[group].a_start > context_lines
                                 ? changes[group].a_start - context_lines
                                 : 0;
    const std::size_t a_hi =
        a_end + context_lines <= a.count ? a_end + context_lines : a.count;
    const std::size_t b_lo =
        changes[group].b_start - (changes[group].a_start - a_lo);
    const std::size_t b_hi = b_end + (a_hi - a_end);

    out += "@@ -";
    AppendRange(out, base + a_lo, a_hi - a_lo);
    out += " +";
    AppendRange(out, base + b_lo, b_hi - b_lo);
    out += " @@\n";

    std::size_t i = a_lo;
    for (std::size_t c = group; c <= last; ++c) {
      for (; i < changes[c].a_start; ++i) {
        AppendDiffLine(out, ' ', a.Line(i));
      }
      for (; i < changes[c].a_start + changes[c].a_lines; ++i) {
        AppendDiffLine(out, '-', a.Line(i));
      }
      for (std::size_t j = changes[c].b_start;
           j < changes[c].b_start + changes[c].b_lines; ++j) {
        AppendDiffLine(out, '+', b.Line(j));
      }
    }
    for (; i < a_hi; ++i) {
      AppendDiffLine(out, ' ', a.Line(i));
    }

    group = last + 1;
  }
}

void AppendRegionLinesBounded(std::string& out, char marker,
                              std::string_view data, std::size_t max_bytes) {
  const std::size_t before = out.size();
  std::size_t start = 0;
  std::size_t omitted_lines = 0;
  while (start < data.size()) {
    const std::size_t nl = data.find('\n', start);
    const std::size_t end = nl == std::string_view::npos ? data.size() : nl + 1;
    const std::string_view line = data.substr(start, end - start);
    if (max_bytes > 0 && out.size() - before > 0 &&
        (out.size() - before) + line.size() + 2u > max_bytes) {
      omitted_lines = CountRegionLines(data.substr(start));
      break;
    }
    AppendDiffLine(out, marker, line);
    start = end;
  }
  if (omitted_lines > 0) {
    out += "... [diff truncated: omitted " + std::to_string(omitted_lines) +
           " lines]\n";
  }
}

std::string SanitizeDiffUtf8(std::string_view raw) {
  std::string valid = read_kernel::SanitizeUtf8(raw);
  if (valid.find('\0') == std::string::npos) {
    return valid;
  }
  std::string out;
  out.reserve(valid.size());
  for (const char ch : valid) {
    if (ch == '\0') {
      out.append("\xEF\xBF\xBD");
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

}  // namespace

std::string MakeUnifiedDiff(std::string_view old_text,
                            std::string_view new_text,
                            std::string_view old_label,
                            std::string_view new_label,
                            const UnifiedDiffOptions& options) {
  if (old_text == new_text) {
    return {};
  }

  const DiffWindow w = FindWindow(old_text, new_text);
  const std::string_view a_slice = old_text.substr(w.lo, w.a_hi - w.lo);
  const std::string_view b_slice = new_text.substr(w.lo, w.b_hi - w.lo);

  std::string out;
  out += "--- ";
  out.append(old_label.data(), old_label.size());
  out += "\n+++ ";
  out.append(new_label.data(), new_label.size());
  out.push_back('\n');

  const std::size_t max_window = std::min<std::size_t>(
      options.max_window_bytes, std::numeric_limits<std::uint32_t>::max());
  if (a_slice.size() > max_window || b_slice.size() > max_window) {
    out += "@@ -";
    AppendRange(out, w.base, CountRegionLines(a_slice));
    out += " +";
    AppendRange(out, w.base, CountRegionLines(b_slice));
    out += " @@\n";
    const std::size_t side_budget =
        options.max_output_bytes > 0
            ? std::max<std::size_t>(1u, options.max_output_bytes / 2u)
            : 0u;
    AppendRegionLinesBounded(out, '-', a_slice, side_budget);
    AppendRegionLinesBounded(out, '+', b_slice, side_budget);
    return SanitizeDiffUtf8(out);
  }

  const DiffSide a = BuildSide(a_slice);
  const DiffSide b = BuildSide(b_slice);

  DiffContext ctx;
  ctx.a = &a;
  ctx.b = &b;
  ctx.a_changed.assign(a.count + 1, 0);
  ctx.b_changed.assign(b.count + 1, 0);
  const auto diag_len = static_cast<std::size_t>(2 * kRegionStepsMax + 3);
  ctx.kvf.assign(diag_len, 0);
  ctx.kvb.assign(diag_len, 0);
  ctx.kv_off = kRegionStepsMax + 1;
  ctx.work = options.work_limit;

  DiffRegion(ctx, 0, a.count, 0, b.count);
  SlideRuns(a, ctx.a_changed);
  SlideRuns(b, ctx.b_changed);

  const std::vector<ChangeSpan> changes =
      CollectChanges(a.count, b.count, ctx.a_changed, ctx.b_changed);
  AppendHunks(out, a, b, changes, w.base, options.context_lines);
  return SanitizeDiffUtf8(out);
}

}  // namespace pike::tools::detail
