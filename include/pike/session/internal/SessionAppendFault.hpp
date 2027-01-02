#pragma once

namespace pike::session::internal {

// Replace the acknowledgement of one successful append close with EIO on the
// calling thread. The underlying file is closed normally.
class ScopedLostAppendAcknowledgement {
 public:
  ScopedLostAppendAcknowledgement();
  ~ScopedLostAppendAcknowledgement();
  ScopedLostAppendAcknowledgement(const ScopedLostAppendAcknowledgement&) =
      delete;
  ScopedLostAppendAcknowledgement& operator=(
      const ScopedLostAppendAcknowledgement&) = delete;
  ScopedLostAppendAcknowledgement(ScopedLostAppendAcknowledgement&&) = delete;
  ScopedLostAppendAcknowledgement& operator=(
      ScopedLostAppendAcknowledgement&&) = delete;

 private:
  bool previous_{};
};

}  // namespace pike::session::internal
