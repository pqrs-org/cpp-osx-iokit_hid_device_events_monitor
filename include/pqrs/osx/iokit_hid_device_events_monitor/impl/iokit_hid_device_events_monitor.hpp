#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <pqrs/osx/iokit_hid_device_events_monitor/impl/delivery.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor/impl/run_loop_state.hpp>

namespace pqrs::osx {
inline void iokit_hid_device_events_monitor::initialize_shared_run_loop_thread(cf::run_loop_thread::failure_policy failure_policy) {
  detail::iokit_hid_device_events_monitor_shared_run_loop_thread::instance().initialize(failure_policy);
}

inline void iokit_hid_device_events_monitor::terminate_shared_run_loop_thread() {
  detail::iokit_hid_device_events_monitor_shared_run_loop_thread::instance().terminate();
}

inline iokit_hid_device_events_monitor::iokit_hid_device_events_monitor(std::weak_ptr<dispatcher::dispatcher> dispatcher,
                                                                        IOHIDDeviceRef device)
    : iokit_hid_device_events_monitor(std::move(dispatcher), device, parameters{}) {
}

inline iokit_hid_device_events_monitor::iokit_hid_device_events_monitor(std::weak_ptr<dispatcher::dispatcher> dispatcher,
                                                                        IOHIDDeviceRef device,
                                                                        const parameters& parameters)
    : iokit_hid_device_events_monitor(std::move(dispatcher), device, parameters, handlers{}) {
}

inline iokit_hid_device_events_monitor::iokit_hid_device_events_monitor(std::weak_ptr<dispatcher::dispatcher> dispatcher,
                                                                        IOHIDDeviceRef device,
                                                                        const parameters& parameters,
                                                                        handlers callbacks)
    : delivery_(std::make_shared<delivery>(std::move(dispatcher))),
      run_loop_state_(std::make_shared<run_loop_state>(detail::iokit_hid_device_events_monitor_shared_run_loop_thread::instance().acquire(), device, parameters, delivery_)) {
  delivery_->set_initial_callbacks(callbacks);
  run_loop_state_->register_device();
}

inline iokit_hid_device_events_monitor::~iokit_hid_device_events_monitor() {
  auto native_callbacks = run_loop_state_->dispose();
  delivery_->deactivate_and_detach(std::move(native_callbacks));
}

inline signal_slot::scoped_connection iokit_hid_device_events_monitor::connect(const handlers& callbacks) {
  auto copy = callbacks;
  return delivery_->connect(copy);
}

inline signal_slot::scoped_connection iokit_hid_device_events_monitor::connect(handlers&& callbacks) {
  return delivery_->connect(callbacks);
}

inline bool iokit_hid_device_events_monitor::seized() const noexcept {
  return delivery_->seized;
}

inline bool iokit_hid_device_events_monitor::dispatcher_thread() const {
  return delivery_->dispatcher_thread();
}
} // namespace pqrs::osx
