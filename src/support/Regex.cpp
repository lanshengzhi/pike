#include "pike/support/Regex.hpp"

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace pike {
namespace regexdetail {

struct Pcre2CodeDeleter {
  void operator()(pcre2_code* code) const noexcept {
    if (code != nullptr) pcre2_code_free(code);
  }
};

struct Pcre2MatchDataDeleter {
  void operator()(pcre2_match_data* data) const noexcept {
    if (data != nullptr) pcre2_match_data_free(data);
  }
};

using UniquePcre2Code = std::unique_ptr<pcre2_code, Pcre2CodeDeleter>;
using UniquePcre2MatchData =
    std::unique_ptr<pcre2_match_data, Pcre2MatchDataDeleter>;

const PCRE2_UCHAR* SafePcre2Data(std::string_view text) noexcept {
  return reinterpret_cast<const PCRE2_UCHAR*>(
      text.data() != nullptr ? text.data() : "");
}

UniquePcre2MatchData NewMatchData(const pcre2_code* code) noexcept {
  if (code == nullptr) return UniquePcre2MatchData{};
  return UniquePcre2MatchData{
      pcre2_match_data_create_from_pattern(code, nullptr)};
}

ErrorBuilder MakeCompileError(int err_code, PCRE2_SIZE err_off) {
  std::array<PCRE2_UCHAR, 256> msg_buf{};
  const int n =
      pcre2_get_error_message(err_code, msg_buf.data(), msg_buf.size());
  const std::string detail =
      n > 0 ? std::string{reinterpret_cast<const char*>(msg_buf.data()),
                          static_cast<std::size_t>(n)}
            : std::string{"regex syntax error"};
  return Fail(ErrorCode::kInvalidArgument, "invalid regex pattern at offset " +
                                               std::to_string(err_off) + ": " +
                                               detail);
}

}  // namespace regexdetail

struct RegexMatchContext::Impl {
  regexdetail::UniquePcre2MatchData data{};
  std::unique_ptr<pcre2_match_context, decltype(&pcre2_match_context_free)>
      limits{nullptr, &pcre2_match_context_free};
};

RegexMatchContext::RegexMatchContext() noexcept = default;
RegexMatchContext::RegexMatchContext(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
RegexMatchContext::~RegexMatchContext() noexcept = default;
RegexMatchContext::RegexMatchContext(RegexMatchContext&& other) noexcept =
    default;
RegexMatchContext& RegexMatchContext::operator=(
    RegexMatchContext&& other) noexcept = default;

struct Regex::Impl {
  regexdetail::UniquePcre2Code code{};
  bool cancellable{};
};

Regex::Regex(PassKey, std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
Regex::~Regex() noexcept = default;
Regex::Regex(Regex&& other) noexcept = default;
Regex& Regex::operator=(Regex&& other) noexcept = default;

Result<Regex> Regex::Compile(std::string_view pattern,
                             const RegexOptions& options) {
  std::uint32_t opts = PCRE2_UTF;
  if (!options.literal) opts |= PCRE2_UCP;
#ifdef PCRE2_MATCH_INVALID_UTF
  opts |= PCRE2_MATCH_INVALID_UTF;
#endif
  if (options.ignore_case) opts |= PCRE2_CASELESS;
  if (options.cancellable && !options.literal) opts |= PCRE2_AUTO_CALLOUT;
  // PCRE2_LITERAL rejects UCP and MULTILINE option bits.
  if (options.literal) {
    opts |= PCRE2_LITERAL;
  } else if (options.multiline) {
    opts |= PCRE2_MULTILINE;
  }
  int err_code = 0;
  PCRE2_SIZE err_off = 0;
  regexdetail::UniquePcre2Code code{
      pcre2_compile(regexdetail::SafePcre2Data(pattern), pattern.size(), opts,
                    &err_code, &err_off, nullptr)};
  if (!code) {
    return regexdetail::MakeCompileError(err_code, err_off);
  }
  if (options.jit && !options.cancellable) {
    (void)pcre2_jit_compile(code.get(), PCRE2_JIT_COMPLETE);
  }
  auto impl = std::make_unique<Impl>();
  impl->code = std::move(code);
  impl->cancellable = options.cancellable;
  return Regex{PassKey{}, std::move(impl)};
}

RegexMatchContext Regex::CreateMatchContext() const noexcept {
  if (impl_ == nullptr || !impl_->code) return RegexMatchContext{};
  auto ctx_impl = std::make_unique<RegexMatchContext::Impl>();
  ctx_impl->data = regexdetail::NewMatchData(impl_->code.get());
  return RegexMatchContext{std::move(ctx_impl)};
}

Result<std::optional<RegexHit>> Regex::SearchLine(
    std::string_view text, RegexMatchContext& ctx,
    const CancelToken& stop) const {
  if (!impl_ || !ctx.impl_ || !ctx.impl_->data) {
    return Fail(ErrorCode::kInternal, "Cannot allocate regex match data");
  }
  if (!impl_->cancellable) {
    return Fail(ErrorCode::kInvalidArgument, "Expected a cancellable regex");
  }
  auto& limits = ctx.impl_->limits;
  if (!limits) {
    limits.reset(pcre2_match_context_create(nullptr));
    if (!limits)
      return Fail(ErrorCode::kInternal, "Cannot allocate regex match context");
    pcre2_set_match_limit(limits.get(), 1'000'000U);
    pcre2_set_depth_limit(limits.get(), 1000U);
    pcre2_set_heap_limit(limits.get(), 8192U);
  }
  auto cancellation = stop;
  pcre2_set_callout(
      limits.get(),
      [](pcre2_callout_block*, void* data) {
        return static_cast<const CancelToken*>(data)->IsCancelled()
                   ? PCRE2_ERROR_CALLOUT
                   : 0;
      },
      &cancellation);
  const int rc = pcre2_match(impl_->code.get(),
                             regexdetail::SafePcre2Data(text), text.size(), 0,
                             PCRE2_NO_JIT, ctx.impl_->data.get(), limits.get());
  pcre2_set_callout(limits.get(), nullptr, nullptr);
  if (stop.IsCancelled())
    return Fail(ErrorCode::kCancelled, "Operation aborted");
  if (rc == PCRE2_ERROR_NOMATCH) return std::nullopt;
  if (rc == PCRE2_ERROR_MATCHLIMIT || rc == PCRE2_ERROR_DEPTHLIMIT ||
      rc == PCRE2_ERROR_HEAPLIMIT || rc == PCRE2_ERROR_NOMEMORY) {
    return Fail(ErrorCode::kBusy, "regex resource limit reached");
  }
  if (rc < 0)
    return Fail(ErrorCode::kInternal,
                "Regex engine error " + std::to_string(rc));
  const auto* offsets = pcre2_get_ovector_pointer(ctx.impl_->data.get());
  if (offsets[0] > offsets[1] || offsets[1] > text.size()) {
    return Fail(ErrorCode::kInternal, "Invalid regex match range");
  }
  return RegexHit{offsets[0], offsets[1]};
}

std::size_t Regex::FindNext(std::string_view text, std::size_t start,
                            RegexMatchContext& ctx) const noexcept {
  if (impl_ == nullptr || !impl_->code || ctx.impl_ == nullptr ||
      !ctx.impl_->data || start > text.size()) {
    return std::string_view::npos;
  }
  const int rc =
      pcre2_match(impl_->code.get(), regexdetail::SafePcre2Data(text),
                  text.size(), start, 0U, ctx.impl_->data.get(), nullptr);
  if (rc < 0) return std::string_view::npos;
  const PCRE2_SIZE* ovec = pcre2_get_ovector_pointer(ctx.impl_->data.get());
  return static_cast<std::size_t>(ovec[0]);
}

bool Regex::IsMatch(std::string_view text) const noexcept {
  auto ctx = CreateMatchContext();
  return FindNext(text, 0U, ctx) != std::string_view::npos;
}

}  // namespace pike
