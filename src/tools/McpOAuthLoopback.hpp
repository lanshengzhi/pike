#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tools::detail {

// Single-attempt non-blocking 127.0.0.1 redirect listener (RFC 8252 section
// 7.3) driven on the EventLoop reactor. Closes its listening socket immediately
// once a callback arrives, times out, or fails.
class LoopbackListener {
 public:
  using CodeCallback = std::move_only_function<void(Result<std::string>)>;

  [[nodiscard]] static Result<std::unique_ptr<LoopbackListener>> Bind(
      pike::EventLoop& loop);

  ~LoopbackListener();
  LoopbackListener(const LoopbackListener&) = delete;
  LoopbackListener& operator=(const LoopbackListener&) = delete;
  LoopbackListener(LoopbackListener&&) = delete;
  LoopbackListener& operator=(LoopbackListener&&) = delete;

  [[nodiscard]] std::string RedirectUri() const;

  void StartWaitForCode(pike::EventLoop::Deadline deadline,
                        std::string_view expected_state,
                        CodeCallback on_complete);

  void CancelWait();

 private:
  struct Connection {
    int fd{-1};
    std::string received{};
    std::string pending_write{};
    bool responded{false};
  };

  explicit LoopbackListener(pike::EventLoop& loop);

  void CloseListener() noexcept;
  void CloseConnection(int fd) noexcept;
  void CloseSockets() noexcept;
  void Finish(Result<std::string> result);
  void MaybeComplete();
  void SetFailure(pike::Error error);
  void Respond(int fd, int status, std::string_view status_text,
               std::string_view body);
  void Flush(int fd);
  void HandleCallback(int fd, std::string_view target);
  void ConnectionReady(int fd, std::uint32_t events);
  void AcceptReady();

  pike::EventLoop& loop_;
  int listen_fd_{-1};
  std::uint16_t port_{0};
  pike::OpId deadline_timer_{0};
  bool waiting_{false};
  CodeCallback on_complete_{};
  std::string expected_state_{};
  std::optional<std::string> code_{};
  std::optional<pike::Error> failure_{};
  std::map<int, Connection> connections_{};
};

}  // namespace pike::tools::detail
