#pragma once

#include <atomic>
#include <functional>
#include <pqrs/dispatcher.hpp>
#include <utility>

namespace hid_monitor_test {
inline std::atomic<bool> reject_submissions{false};
inline std::atomic<size_t> rejected_submissions{0};

// Reject only monitor submissions, keeping the real dispatcher and its probes
// alive. This avoids terminating a dispatcher that still has attached clients.
class submission_rejection final {
public:
  submission_rejection() {
    rejected_submissions = 0;
    reject_submissions = true;
  }

  ~submission_rejection() {
    reject_submissions = false;
  }

  submission_rejection(const submission_rejection&) = delete;
  submission_rejection& operator=(const submission_rejection&) = delete;

  [[nodiscard]] size_t count() const noexcept {
    return rejected_submissions.load();
  }
};

template <typename Client>
bool submit_to_dispatcher(const Client& client, std::function<void()> function) {
  if (reject_submissions) {
    ++rejected_submissions;
    return false;
  }
  return client.enqueue_to_dispatcher(std::move(function));
}
} // namespace hid_monitor_test
