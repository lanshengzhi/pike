#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>

namespace pike {

// Compilation options for `Regex`. Patterns are compiled with PCRE2 UTF (and
// UCP unless `literal` is set); `literal` treats metacharacters verbatim.
struct RegexOptions {
  bool ignore_case{false};
  bool multiline{false};
  bool literal{false};
  bool jit{true};
  // Enable callouts for cancellable searches. This takes precedence over JIT.
  bool cancellable{false};
};

struct RegexHit {
  std::size_t start{};
  std::size_t end{};
};

class Regex;

// Reusable per-thread PCRE2 match state for repeated `FindNext` scans without
// reallocating match buffers on every lookup. A default-constructed context
// matches nothing until assigned from `Regex::CreateMatchContext()`. Move-only
// and not safe to share concurrently across threads.
class RegexMatchContext {
 public:
  RegexMatchContext() noexcept;
  ~RegexMatchContext() noexcept;
  RegexMatchContext(const RegexMatchContext&) = delete;
  RegexMatchContext& operator=(const RegexMatchContext&) = delete;
  RegexMatchContext(RegexMatchContext&& other) noexcept;
  RegexMatchContext& operator=(RegexMatchContext&& other) noexcept;

 private:
  struct Impl;
  explicit RegexMatchContext(std::unique_ptr<Impl> impl) noexcept;
  friend class Regex;

  std::unique_ptr<Impl> impl_;
};

// Move-only RAII compiled PCRE2 regular expression. The underlying PCRE2
// handle is immutable after compilation and safe for concurrent matching
// across threads (each thread using its own `RegexMatchContext`).
class Regex {
 public:
  // Compiles `pattern`. Returns ErrorCode::kInvalidArgument with an
  // "invalid regex pattern at offset ..." diagnostic on malformed patterns.
  [[nodiscard]] static Result<Regex> Compile(std::string_view pattern,
                                             const RegexOptions& options = {});

  ~Regex() noexcept;
  Regex(const Regex&) = delete;
  Regex& operator=(const Regex&) = delete;
  Regex(Regex&& other) noexcept;
  Regex& operator=(Regex&& other) noexcept;

  // Returns true when `pattern` matches anywhere in `text` (unanchored
  // substring search).
  [[nodiscard]] bool IsMatch(std::string_view text) const noexcept;

  // Creates reusable match state for repeated `FindNext` scans of patterns
  // compiled from this `Regex`.
  [[nodiscard]] RegexMatchContext CreateMatchContext() const noexcept;

  // Requires cancellable compilation. Reports a resource limit as kBusy,
  // cancellation as kCancelled and a successful search with no hit as nullopt.
  [[nodiscard]] Result<std::optional<RegexHit>> SearchLine(
      std::string_view text, RegexMatchContext& ctx,
      const CancelToken& stop) const;

  // Finds the byte offset of the first match at or after `start` in `text`, or
  // `std::string_view::npos` when there is no match (or `start` is past the end
  // of `text` or `ctx` holds no match state).
  [[nodiscard]] std::size_t FindNext(std::string_view text, std::size_t start,
                                     RegexMatchContext& ctx) const noexcept;

 private:
  struct Impl;
  struct PassKey {
    explicit PassKey() = default;
  };

 public:
  Regex(PassKey, std::unique_ptr<Impl> impl) noexcept;

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike
