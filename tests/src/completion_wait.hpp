#pragma once

#include <future>
#include <memory>
#include <mutex>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/thread_wait.hpp>
#include <stdexcept>
#include <utility>

namespace hid_monitor_test {
struct completion_gate final {
  std::promise<void> waiting;
  std::shared_future<void> waited{waiting.get_future()};
  std::promise<void> release;
  std::shared_future<void> released{release.get_future()};
};

inline std::mutex completion_gate_mutex;
inline std::shared_ptr<completion_gate> next_completion_gate;

// Reproduce preemption immediately after native cleanup notifies its waiter.
// This affects only the test translation unit, without a production test hook.
class completion_pause final {
public:
  completion_pause() {
    std::lock_guard lock(completion_gate_mutex);
    next_completion_gate = gate_;
  }

  ~completion_pause() {
    {
      std::lock_guard lock(completion_gate_mutex);
      if (next_completion_gate == gate_) {
        next_completion_gate.reset();
      }
    }
    gate_->release.set_value();
  }

  void wait_until_waiting() const {
    if (gate_->waited.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
      throw std::runtime_error("native cleanup wait did not begin");
    }
  }

  completion_pause(const completion_pause&) = delete;
  completion_pause& operator=(const completion_pause&) = delete;

private:
  std::shared_ptr<completion_gate> gate_{std::make_shared<completion_gate>()};
};

class completion_wait final {
public:
  void wait_notice() {
    auto gate = [] {
      std::lock_guard lock(completion_gate_mutex);
      return next_completion_gate;
    }();
    if (gate) {
      gate->waiting.set_value();
    }
    wait_->wait_notice();
  }

  void notify() {
    wait_->notify();
    auto gate = [] {
      std::lock_guard lock(completion_gate_mutex);
      return std::exchange(next_completion_gate, {});
    }();
    if (gate) {
      gate->released.wait();
    }
  }

private:
  std::shared_ptr<pqrs::thread_wait> wait_{pqrs::make_thread_wait()};
};
} // namespace hid_monitor_test

namespace pqrs {
inline auto make_hid_monitor_test_thread_wait() {
  return std::make_shared<hid_monitor_test::completion_wait>();
}
} // namespace pqrs
