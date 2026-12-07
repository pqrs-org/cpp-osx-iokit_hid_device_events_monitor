#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <atomic>
#include <utility>

namespace pqrs::osx {
// Hold signals separately from the public object so an in-flight callback
// can finish even if it releases the last owner of the monitor.
struct iokit_hid_device_events_monitor::delivery final : dispatcher::extra::dispatcher_client,
                                                         std::enable_shared_from_this<delivery> {
  dispatcher::extra::dispatcher_client_constructor_exception_guard guard{*this};

  explicit delivery(std::weak_ptr<dispatcher::dispatcher> dispatcher)
      : dispatcher_client(std::move(dispatcher)) {
    guard.initialize();
  }

  ~delivery() override {
    detach_from_dispatcher();
  }

  [[nodiscard]] bool can_deliver() const {
    if (auto dispatcher = weak_dispatcher_.lock(); dispatcher && active) {
      // Attaching the existing ID is idempotent and checks for termination
      // under the dispatcher lock without adding work to its queue.
      return dispatcher->attach(object_id_);
    }
    return false;
  }

  template <typename Function>
  bool post(Function function) {
    if (!active) {
      return false;
    }
    // Keep the client attached until queued work releases its captures.
    // Detaching earlier would destroy captures under the dispatcher lock.
    return enqueue_to_dispatcher([self = shared_from_this(), function = std::move(function)] {
      if (self->active) {
        function(*self);
      }
    });
  }

  std::atomic<bool> active{true};
  std::atomic<bool> seized{false};
  nod::signal<void(const started_event&)> started;
  nod::signal<void(const stopped_event&)> stopped;
  nod::signal<void()> device_removed;
  nod::signal<void(const input_values&)> input_values_arrived;
  nod::signal<void(const input_report&)> input_report_arrived;
  nod::signal<void(const std::string&, iokit_return)> error_occurred;
};
} // namespace pqrs::osx
