#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>

namespace pike::session::detail {

inline std::uint64_t Mix64(std::uint64_t value) noexcept {
  value += 0x9e3779b97f4a7c15ULL;
  value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
  value ^= value >> 31U;
  return value;
}

inline std::uint64_t NextEntropy64() noexcept {
  static std::atomic<std::uint64_t> counter{0};
  const std::uint64_t seq =
      counter.fetch_add(1, std::memory_order_relaxed) * 0x9e3779b97f4a7c15ULL;
  std::uint64_t value = static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  value ^= static_cast<std::uint64_t>(::getpid()) << 32U;
  value ^= seq;
  return Mix64(value);
}

inline std::int64_t NowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// Formats Unix epoch milliseconds as ISO-8601 UTC with millisecond precision:
// YYYY-MM-DDTHH:MM:SS.mmmZ (matching JS Date.toISOString()).
inline std::string FormatIsoTimestampMs(std::int64_t epoch_ms) {
  std::int64_t seconds = epoch_ms / 1000;
  std::int64_t millis = epoch_ms % 1000;
  if (millis < 0) {
    millis += 1000;
    --seconds;
  }
  const std::time_t sec_time = static_cast<std::time_t>(seconds);
  std::tm utc{};
  if (::gmtime_r(&sec_time, &utc) == nullptr) {
    return "1970-01-01T00:00:00.000Z";
  }
  std::array<char, 80> buf{};
  std::snprintf(buf.data(), buf.size(), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
                utc.tm_min, utc.tm_sec, static_cast<int>(millis));
  return std::string{buf.data()};
}

// Parses ISO-8601 UTC timestamps (`YYYY-MM-DDTHH:MM:SS[.fff]Z`) to epoch ms.
inline std::optional<std::int64_t> ParseIsoTimestampMs(std::string_view iso) {
  if (iso.size() < 20) {
    return std::nullopt;
  }
  auto parse_digits = [&](std::size_t pos, std::size_t len, int& out) -> bool {
    if (pos + len > iso.size()) {
      return false;
    }
    int v = 0;
    for (std::size_t i = 0; i < len; ++i) {
      const char c = iso[pos + i];
      if (c < '0' || c > '9') {
        return false;
      }
      v = v * 10 + (c - '0');
    }
    out = v;
    return true;
  };
  int year = 0, mon = 0, day = 0, hour = 0, min = 0, sec = 0;
  if (!parse_digits(0, 4, year) || iso[4] != '-' || !parse_digits(5, 2, mon) ||
      iso[7] != '-' || !parse_digits(8, 2, day) ||
      (iso[10] != 'T' && iso[10] != 't' && iso[10] != ' ') ||
      !parse_digits(11, 2, hour) || iso[13] != ':' ||
      !parse_digits(14, 2, min) || iso[16] != ':' ||
      !parse_digits(17, 2, sec)) {
    return std::nullopt;
  }
  int millis = 0;
  std::size_t idx = 19;
  if (idx < iso.size() && iso[idx] == '.') {
    ++idx;
    int scale = 100;
    while (idx < iso.size() && iso[idx] >= '0' && iso[idx] <= '9') {
      if (scale > 0) {
        millis += (iso[idx] - '0') * scale;
        scale /= 10;
      }
      ++idx;
    }
  }
  int tz_offset_sec = 0;
  if (idx < iso.size() && (iso[idx] == '+' || iso[idx] == '-')) {
    const int sign = iso[idx] == '+' ? 1 : -1;
    int tz_h = 0, tz_m = 0;
    if (parse_digits(idx + 1, 2, tz_h) && idx + 5 <= iso.size()) {
      const std::size_t m_pos =
          (idx + 3 < iso.size() && iso[idx + 3] == ':') ? idx + 4 : idx + 3;
      if (parse_digits(m_pos, 2, tz_m)) {
        tz_offset_sec = sign * (tz_h * 3600 + tz_m * 60);
      }
    }
  }
  std::tm utc{};
  utc.tm_year = year - 1900;
  utc.tm_mon = mon - 1;
  utc.tm_mday = day;
  utc.tm_hour = hour;
  utc.tm_min = min;
  utc.tm_sec = sec;
  const std::time_t epoch_sec = ::timegm(&utc);
  if (epoch_sec == static_cast<std::time_t>(-1) && year != 1969) {
    return std::nullopt;
  }
  return (static_cast<std::int64_t>(epoch_sec) - tz_offset_sec) * 1000 + millis;
}

// RFC 9562 UUIDv7 session identifier.
inline std::string GenerateSessionId() {
  const std::uint64_t ms = static_cast<std::uint64_t>(NowMs());
  const std::uint64_t r1 = NextEntropy64();
  const std::uint64_t r2 = NextEntropy64();

  const std::uint32_t time_hi =
      static_cast<std::uint32_t>((ms >> 16U) & 0xFFFFFFFFULL);
  const std::uint16_t time_lo = static_cast<std::uint16_t>(ms & 0xFFFFULL);
  const std::uint16_t ver_rand_a =
      static_cast<std::uint16_t>(0x7000U | (r1 & 0x0FFFU));
  const std::uint16_t var_rand_b_hi =
      static_cast<std::uint16_t>(0x8000U | ((r1 >> 16U) & 0x3FFFU));
  const std::uint64_t rand_b_lo = r2 & 0xFFFFFFFFFFFFULL;

  std::array<char, 64> buf{};
  std::snprintf(buf.data(), buf.size(), "%08x-%04x-%04x-%04x-%012llx", time_hi,
                time_lo, ver_rand_a, var_rand_b_hi,
                static_cast<unsigned long long>(rand_b_lo));
  return std::string{buf.data()};
}

// Short 8-hex entry id.
inline std::string GenerateShortHexId() {
  const std::uint32_t value = static_cast<std::uint32_t>(NextEntropy64());
  std::array<char, 9> hex{};
  std::snprintf(hex.data(), hex.size(), "%08x", value);
  return std::string{hex.data()};
}

}  // namespace pike::session::detail
