#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <unistd.h>

namespace pike::session::detail {

// Process-unique, time-ordered opaque id. Avoids std::random_device (which can
// throw) under -fno-exceptions while still separating concurrent processes.
inline std::string GenerateId(std::string_view prefix) {
  static std::atomic<std::uint64_t> counter{0};
  std::uint64_t value = static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  value ^= static_cast<std::uint64_t>(::getpid()) << 32U;
  value ^= counter.fetch_add(1, std::memory_order_relaxed) *
           0x9e3779b97f4a7c15ULL;
  // splitmix64 finalizer spreads adjacent timestamps across the id space.
  value += 0x9e3779b97f4a7c15ULL;
  value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
  value ^= value >> 31U;

  char hex[17];
  std::snprintf(hex, sizeof(hex), "%016llx",
                static_cast<unsigned long long>(value));
  std::string id{prefix};
  id += hex;
  return id;
}

}  // namespace pike::session::detail
