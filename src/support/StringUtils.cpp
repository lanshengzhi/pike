#include "pike/support/StringUtils.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace pike {

std::uint64_t CountNewlinesFast(const char* data, std::size_t len) noexcept {
  std::uint64_t count = 0U;
  std::size_t i = 0U;
#if defined(__SSE2__)
  const __m128i lf = _mm_set1_epi8('\n');
  while (i + 16U <= len) {
    __m128i v;
    std::memcpy(&v, data + i, sizeof(v));
    const unsigned mask =
        static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, lf)));
    count += static_cast<std::uint64_t>(std::popcount(mask));
    i += 16U;
  }
#endif
  while (i < len) {
    if (data[i] == '\n') ++count;
    ++i;
  }
  return count;
}

}  // namespace pike
