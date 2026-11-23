#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <memory>

namespace pike {

// Internal libcurl multi-socket transport engine owned by HttpClient.
// All callbacks run on the single-threaded EventLoop; <curl/curl.h> stays
// private to CurlDriver.cpp.
class CurlDriver {
 public:
  using Handlers = HttpClient::Handlers;

  explicit CurlDriver(EventLoop& loop);
  ~CurlDriver();
  CurlDriver(const CurlDriver&) = delete;
  CurlDriver& operator=(const CurlDriver&) = delete;
  CurlDriver(CurlDriver&&) = delete;
  CurlDriver& operator=(CurlDriver&&) = delete;

  [[nodiscard]] Result<OpId> Start(HttpRequest request, Handlers handlers);
  [[nodiscard]] bool Cancel(OpId op) noexcept;
  [[nodiscard]] std::size_t InFlightCount() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike
