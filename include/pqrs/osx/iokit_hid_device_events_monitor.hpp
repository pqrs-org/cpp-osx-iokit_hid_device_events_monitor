#pragma once

// pqrs::osx::iokit_hid_device_events_monitor v5.3.0

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDQueue.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <nod/nod.hpp>
#include <optional>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/osx/chrono.hpp>
#include <pqrs/osx/iokit_hid_device.hpp>
#include <pqrs/osx/iokit_return.hpp>
#include <pqrs/osx/iokit_types.hpp>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pqrs::osx {
class iokit_hid_device_events_monitor final : public dispatcher::extra::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::extra::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

public:
  struct started_event final {
    IOOptionBits open_options;
  };

  enum class stop_reason {
    requested,
    reopen,
    device_removal,
  };

  struct stopped_event final {
    // Empty if monitoring stopped before the device opened.
    std::optional<IOOptionBits> previous_open_options;
    stop_reason reason;
  };

  enum class stop_result {
    stopped,    // The device has closed or was already closed.
    deferred,   // Input delivery or can_close prevented this attempt.
    superseded, // A newer request or device removal took precedence.
  };

  struct input_values final {
    not_null_shared_ptr_t<std::vector<cf::cf_ptr<IOHIDValueRef>>> values;
    // The open mode when these values were received.
    bool seized;
  };

  struct input_report final {
    uint32_t report_id;
    // The bytes are valid only for the duration of the signal invocation.
    std::span<const uint8_t> report;
    chrono::absolute_time_point time_stamp;
    // The open mode when this report was received.
    bool seized;
  };

  //
  // Signals (invoked from the dispatcher thread)
  //

  nod::signal<void(const started_event&)> started;
  nod::signal<void(const stopped_event&)> stopped;
  nod::signal<void(const input_values&)> input_values_arrived;
  nod::signal<void(const input_report&)> input_report_arrived;
  nod::signal<void(const std::string&, iokit_return)> error_occurred;

  //
  // Methods
  //

  iokit_hid_device_events_monitor(const iokit_hid_device_events_monitor&) = delete;

  struct parameters final {
    bool observe_input_values{true};
    bool observe_input_reports{false};

    // Invoked synchronously and serially in the supplied run_loop_thread.
    // The same monitor instance never invokes this filter concurrently.
    // The filter must not destroy this monitor synchronously.
    std::function<bool(uint32_t report_id,
                       std::span<const uint8_t> report)>
        input_report_filter;

    // Invoked synchronously in the supplied run_loop_thread after each
    // successful device open and before the first input report is delivered.
    // Use this callback to reset state retained by input_report_filter.
    // It is never invoked concurrently with input_report_filter for the same
    // monitor instance and must not destroy this monitor synchronously.
    std::function<void()> input_report_filter_started;

    // Called on the device run loop before opening or changing the open mode.
    // Return false to defer the change while keeping any existing open mode.
    // The callback must not destroy the monitor synchronously.
    std::function<bool(IOOptionBits)> can_open;
  };

  // CFRunLoopRun may get stuck in rare cases if cf::run_loop_thread generation is repeated frequently in macOS 13.
  // If such a condition occurs, cf::run_loop_thread detects it and calls abort to avoid it.
  // However, to avoid the problem itself, cf::run_loop_thread should be provided externally instead of having it internally.
  iokit_hid_device_events_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                                  not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
                                  IOHIDDeviceRef device)
      : iokit_hid_device_events_monitor(weak_dispatcher,
                                        run_loop_thread,
                                        device,
                                        parameters{}) {
  }

  iokit_hid_device_events_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                                  not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
                                  IOHIDDeviceRef device,
                                  const parameters& parameters)
      : dispatcher_client(weak_dispatcher),
        run_loop_thread_(run_loop_thread),
        hid_device_(device),
        parameters_(parameters) {
    dispatcher_client_constructor_exception_guard_.initialize(
        [&] {
          if (parameters_.observe_input_reports) {
            constexpr size_t minimum_input_report_buffer_size = 1024;

            auto size = minimum_input_report_buffer_size;
            if (auto max_input_report_size = hid_device_.find_max_input_report_size()) {
              if (*max_input_report_size > static_cast<int64_t>(size)) {
                size = static_cast<size_t>(*max_input_report_size);
              }
            }
            input_report_buffer_.resize(size);
          }

          // Schedule device

          if (CFRunLoopGetCurrent() == run_loop_thread_->get_run_loop()) {
            schedule_device();
          } else {
            auto wait = make_thread_wait();

            run_loop_thread_->enqueue(^{
              schedule_device();
              wait->notify();
            });

            wait->wait_notice();
          }
        });
  }

  ~iokit_hid_device_events_monitor() override {
    *run_loop_callbacks_active_ = false;

    //
    // dispatcher_client
    //

    detach_from_dispatcher();

    //
    // run_loop_thread
    //

    if (CFRunLoopGetCurrent() == run_loop_thread_->get_run_loop()) {
      cleanup_device();
    } else {
      auto wait = make_thread_wait();

      run_loop_thread_->enqueue(^{
        cleanup_device();
        wait->notify();
      });

      wait->wait_notice();
    }
  }

  void async_start(IOOptionBits open_options,
                   std::chrono::milliseconds open_timer_interval) {
    {
      std::lock_guard<std::mutex> lock(open_options_mutex_);

      requested_open_options_ = open_options;
      ++requested_open_options_generation_;
      close_input_fence_.reset();
    }

    enqueue_on_run_loop([this, open_timer_interval] {
      open_timer_.start(
          [this] {
            enqueue_on_run_loop([this] {
              start();
            });
          },
          open_timer_interval);
    });
  }

  void async_stop() {
    request_stop({}, {});
  }

  // Attempt to stop once. For a seized device, wait for input accepted at the
  // first attempt to be delivered before checking can_close on the device run
  // loop. A deferred attempt leaves the device open. Retries keep the same
  // delivery boundary even if more input arrives.
  // can_close must not destroy the monitor synchronously.
  // completion runs on the dispatcher after any stopped signal for this attempt.
  // Pending completions are canceled when the monitor detaches.
  void async_try_stop(std::function<bool()> can_close,
                      std::function<void(stop_result)> completion) {
    request_stop(std::move(can_close), std::move(completion));
  }

  [[nodiscard]] bool seized() const {
    std::lock_guard<std::mutex> lock(open_options_mutex_);

    return current_open_options_ != std::nullopt
               ? (*current_open_options_ & kIOHIDOptionsTypeSeizeDevice)
               : false;
  }

private:
  void enqueue_on_run_loop(std::function<void()> callback) {
    // The device run loop serializes callbacks with cleanup. In particular,
    // cleanup can run inline on that thread with callbacks still queued.
    auto active = run_loop_callbacks_active_;
    run_loop_thread_->enqueue(^{
      if (active->load()) {
        callback();
      }
    });
  }

  void request_stop(std::function<bool()> can_close,
                    std::function<void(stop_result)> completion) {
    uint64_t requested_open_options_generation = 0;
    bool canceled_pending_open = false;

    {
      std::lock_guard<std::mutex> lock(open_options_mutex_);

      if (!completion && !requested_open_options_ && !current_open_options_) {
        return;
      }

      canceled_pending_open = requested_open_options_.has_value();
      requested_open_options_ = std::nullopt;
      requested_open_options_generation = ++requested_open_options_generation_;
      if (!can_close) {
        close_input_fence_.reset();
      }
    }

    enqueue_on_run_loop([this,
                         requested_open_options_generation,
                         canceled_pending_open,
                         can_close = std::move(can_close),
                         completion = std::move(completion)] {
      auto result = stop({
          .reason = stop_reason::requested,
          .requested_open_options_generation = requested_open_options_generation,
          .can_close = can_close,
          .canceled_pending_open = canceled_pending_open,
      });
      if (completion) {
        enqueue_to_dispatcher([completion, result] {
          completion(result);
        });
      }
    });
  }

  void schedule_device() {
    if (auto d = hid_device_.get_device()) {
      if (!input_report_buffer_.empty()) {
        IOHIDDeviceRegisterInputReportCallback(*d,
                                               input_report_buffer_.data(),
                                               static_cast<CFIndex>(input_report_buffer_.size()),
                                               static_input_report_callback,
                                               this);
      }

      IOHIDDeviceRegisterRemovalCallback(*d,
                                         static_device_removal_callback,
                                         this);

      IOHIDDeviceScheduleWithRunLoop(*d,
                                     run_loop_thread_->get_run_loop(),
                                     kCFRunLoopCommonModes);
    }
  }

  void cleanup_device() {
    stop({});

    if (auto d = hid_device_.get_device()) {
      if (!input_report_buffer_.empty()) {
        IOHIDDeviceRegisterInputReportCallback(*d,
                                               input_report_buffer_.data(),
                                               static_cast<CFIndex>(input_report_buffer_.size()),
                                               nullptr,
                                               nullptr);
      }

      IOHIDDeviceUnscheduleFromRunLoop(*d,
                                       run_loop_thread_->get_run_loop(),
                                       kCFRunLoopCommonModes);
    }
  }

  void start() {
    bool needs_stop = false;
    IOOptionBits open_options = kIOHIDOptionsTypeNone;
    uint64_t request_generation = 0;

    auto device = hid_device_.get_device();
    if (!device) {
      goto finish;
    }

    //
    // Check requested_open_options_
    //

    {
      std::lock_guard<std::mutex> lock(open_options_mutex_);

      if (requested_open_options_ == std::nullopt ||
          requested_open_options_ == current_open_options_) {
        goto finish;
      }

      if (current_open_options_) {
        needs_stop = true;
      }

      open_options = *requested_open_options_;
      request_generation = requested_open_options_generation_;
    }

    // Check an open mode change before closing the current observation.
    if (needs_stop &&
        ((parameters_.can_open && !parameters_.can_open(open_options)) ||
         stop({
             .reason = stop_reason::reopen,
             .requested_open_options_generation = request_generation,
         }) != stop_result::stopped)) {
      return;
    }

    //
    // Open the device
    //

    // Start queue before `IOHIDDeviceOpen` in order to avoid events drop.
    if (parameters_.observe_input_values) {
      start_input_values_queue();
    }

    if ((!needs_stop && parameters_.can_open && !parameters_.can_open(open_options)) ||
        !is_current_request(request_generation)) {
      stop_input_values_queue();
      return;
    }

    {
      iokit_return r = IOHIDDeviceOpen(*device,
                                       open_options);
      if (!r) {
        if (last_open_error_ != r) {
          last_open_error_ = r;
          enqueue_to_dispatcher([this, r] {
            error_occurred("IOHIDDeviceOpen is failed.", r);
          });
        }

        // Retry
        return;
      }
    }

    last_open_error_ = kIOReturnSuccess;

    {
      std::lock_guard<std::mutex> lock(open_options_mutex_);

      current_open_options_ = open_options;
    }

    if (!input_report_buffer_.empty() &&
        parameters_.input_report_filter_started) {
      try {
        parameters_.input_report_filter_started();
      } catch (...) {
        // Ignore exceptions from the lifecycle callback.
      }
    }

    enqueue_to_dispatcher([this, open_options] {
      started({.open_options = open_options});
    });

  finish:
    open_timer_.stop();
  }

  struct stop_arguments final {
    std::optional<stop_reason> reason; // Empty during destruction.
    std::optional<uint64_t> requested_open_options_generation;
    std::function<bool()> can_close;
    bool canceled_pending_open{false};
  };

  [[nodiscard]] bool is_current_request(std::optional<uint64_t> generation) const {
    if (!generation) {
      return true;
    }

    std::lock_guard<std::mutex> lock(open_options_mutex_);
    return *generation == requested_open_options_generation_;
  }

  stop_result stop(stop_arguments args) {
    // Since `stop()` can be called from within `start()`,
    // we must not stop `open_timer_` in `stop()` in order to preserve the retry when `IOHIDDeviceOpen` error.

    std::optional<IOOptionBits> open_options;
    std::optional<uint64_t> close_input_fence;
    bool should_emit_stopped = false;

    {
      std::lock_guard<std::mutex> lock(open_options_mutex_);

      if (args.requested_open_options_generation &&
          *args.requested_open_options_generation != requested_open_options_generation_) {
        return stop_result::superseded;
      }

      if (!args.reason || args.reason == stop_reason::device_removal) {
        should_emit_stopped = args.reason && (requested_open_options_ || current_open_options_ || input_values_queue_);
        requested_open_options_.reset();
        ++requested_open_options_generation_;
      } else {
        should_emit_stopped = current_open_options_.has_value() || args.canceled_pending_open;
      }

      open_options = current_open_options_;
      close_input_fence = close_input_fence_;
    }

    if (args.can_close && open_options && (*open_options & kIOHIDOptionsTypeSeizeDevice)) {
      if (!close_input_fence) {
        // Read at most one queue's worth of values before setting the boundary.
        // A constantly refilled queue must not extend the stop attempt.
        input_values_available_callback(input_values_queue_capacity_);

        std::lock_guard<std::mutex> lock(open_options_mutex_);
        if (args.requested_open_options_generation != requested_open_options_generation_) {
          return stop_result::superseded;
        }
        close_input_fence_ = queued_input_sequence_;
        close_input_fence = close_input_fence_;
      }

      const auto can_close = completed_input_sequence_->load() >= *close_input_fence && args.can_close();
      // The predicate can run while a new start or stop is requested.
      if (!is_current_request(args.requested_open_options_generation)) {
        return stop_result::superseded;
      }
      if (!can_close) {
        return stop_result::deferred;
      }

      // Forward values that arrived during the predicate before posting stopped.
      // These values do not extend the delivery boundary.
      input_values_available_callback(input_values_queue_capacity_);
    }

    if (!is_current_request(args.requested_open_options_generation)) {
      return stop_result::superseded;
    }

    //
    // The stop request is valid at this point, so release the resources and close the device.
    //

    // Stop value delivery before closing the device to prevent callbacks during IOHIDDeviceClose.
    stop_input_values_queue();

    auto device = hid_device_.get_device();
    if (device && open_options) {
      IOHIDDeviceClose(*device,
                       *open_options);
    }

    {
      std::lock_guard<std::mutex> lock(open_options_mutex_);

      current_open_options_ = std::nullopt;
      close_input_fence_.reset();
    }

    if (should_emit_stopped) {
      enqueue_to_dispatcher([this, event = stopped_event{.previous_open_options = open_options, .reason = *args.reason}] {
        stopped(event);
      });
    }
    return stop_result::stopped;
  }

  void start_input_values_queue() {
    if (!input_values_queue_) {
      input_values_queue_ = hid_device_.make_queue(input_values_queue_capacity_);

      if (input_values_queue_) {
        for (const auto& e : hid_device_.make_elements()) {
          IOHIDQueueAddElement(*input_values_queue_, *e);
        }

        IOHIDQueueRegisterValueAvailableCallback(*input_values_queue_,
                                                 static_input_values_available_callback,
                                                 this);

        IOHIDQueueScheduleWithRunLoop(*input_values_queue_,
                                      run_loop_thread_->get_run_loop(),
                                      kCFRunLoopCommonModes);

        IOHIDQueueStart(*input_values_queue_);
      }
    }
  }

  void stop_input_values_queue() {
    if (input_values_queue_) {
      IOHIDQueueStop(*input_values_queue_);

      // IOHIDQueueUnscheduleFromRunLoop might cause SIGSEGV if it is not called in run_loop_thread_.

      IOHIDQueueUnscheduleFromRunLoop(*input_values_queue_,
                                      run_loop_thread_->get_run_loop(),
                                      kCFRunLoopCommonModes);

      input_values_queue_ = nullptr;
    }
  }

  static void static_device_removal_callback(void* context,
                                             IOReturn result,
                                             void* sender) {
    if (result != kIOReturnSuccess) {
      return;
    }

    auto self = static_cast<iokit_hid_device_events_monitor*>(context);
    if (!self) {
      return;
    }

    self->device_removal_callback();
  }

  void device_removal_callback() {
    stop({
        .reason = stop_reason::device_removal,
    });
  }

  static void static_input_values_available_callback(void* context,
                                                     IOReturn result,
                                                     void* sender) {
    if (result != kIOReturnSuccess) {
      return;
    }

    auto self = static_cast<iokit_hid_device_events_monitor*>(context);
    if (!self) {
      return;
    }

    self->input_values_available_callback();
  }

  void input_values_available_callback(size_t max_values = std::numeric_limits<size_t>::max()) {
    if (input_values_queue_) {
      not_null_shared_ptr_t<std::vector<cf::cf_ptr<IOHIDValueRef>>> values = std::make_shared<std::vector<cf::cf_ptr<IOHIDValueRef>>>();

      while (values->size() < max_values) {
        auto value = cf::adopt_cf_ptr(IOHIDQueueCopyNextValueWithTimeout(*input_values_queue_, 0.0));
        if (!value) {
          break;
        }
        values->emplace_back(std::move(value));
      }
      if (values->empty()) {
        return;
      }

      // macOS Catalina (10.15) call the `ValueAvailableCallback`
      // even if `IOHIDDeviceOpen` is failed. (A bug of macOS)
      // Thus, we should ignore the events when `IOHIDDeviceOpen` is failed.
      // (== open_options_ == std::nullopt)

      bool seized;
      {
        std::lock_guard<std::mutex> lock(open_options_mutex_);

        if (!current_open_options_) {
          return;
        }
        seized = (*current_open_options_ & kIOHIDOptionsTypeSeizeDevice) != 0;
      }

      enqueue_input_callback([this, values, seized] {
        input_values_arrived({
            .values = values,
            .seized = seized,
        });
      });
    }
  }

  static void static_input_report_callback(void* context,
                                           IOReturn result,
                                           void* sender,
                                           IOHIDReportType type,
                                           uint32_t report_id,
                                           uint8_t* report,
                                           CFIndex report_length) {
    auto self = static_cast<iokit_hid_device_events_monitor*>(context);
    if (!self) {
      return;
    }

    if (result != kIOReturnSuccess) {
      self->input_report_error_callback(result);
      return;
    }

    if (type != kIOHIDReportTypeInput ||
        report == nullptr ||
        report_length < 0) {
      return;
    }

    self->input_report_callback(report_id,
                                std::span<const uint8_t>(report,
                                                         static_cast<size_t>(report_length)));
  }

  void input_report_error_callback(IOReturn result) {
    // The input report callback is registered before IOHIDDeviceOpen and remains
    // registered while the device is closed. Report errors should be emitted
    // only while the device is successfully open.
    {
      std::lock_guard<std::mutex> lock(open_options_mutex_);

      if (!current_open_options_) {
        return;
      }
    }

    iokit_return r = result;
    enqueue_to_dispatcher([this, r] {
      error_occurred("input report callback error", r);
    });
  }

  void input_report_callback(uint32_t report_id,
                             std::span<const uint8_t> report) {
    // macOS may invoke callbacks even if IOHIDDeviceOpen failed. Apply the same
    // guard used by input_values_available_callback.
    bool seized;
    {
      std::lock_guard<std::mutex> lock(open_options_mutex_);

      if (!current_open_options_) {
        return;
      }
      seized = (*current_open_options_ & kIOHIDOptionsTypeSeizeDevice) != 0;
    }

    // Capture the arrival time in run_loop_thread_ before filtering and
    // dispatching, so dispatcher congestion does not change the event time.
    auto time_stamp = chrono::mach_absolute_time_point();

    // Run the filter before copying the borrowed IOKit buffer or enqueueing work
    // to the dispatcher. The filter is invoked synchronously in run_loop_thread_.
    if (parameters_.input_report_filter) {
      try {
        if (!parameters_.input_report_filter(report_id, report)) {
          return;
        }
      } catch (...) {
        // Treat filter exceptions as rejected reports.
        return;
      }
    }

    auto report_copy = std::make_shared<std::vector<uint8_t>>(report.begin(),
                                                              report.end());

    enqueue_input_callback([this, report_id, report_copy, time_stamp, seized] {
      input_report_arrived({
          .report_id = report_id,
          .report = std::span<const uint8_t>(*report_copy),
          .time_stamp = time_stamp,
          .seized = seized,
      });
    });
  }

  template <typename Callback>
  void enqueue_input_callback(Callback callback) {
    const auto sequence = queued_input_sequence_ + 1;
    if (enqueue_to_dispatcher([completed = completed_input_sequence_, sequence, callback = std::move(callback)] {
          callback();
          // The callback can destroy the monitor. Retain the sequence counter independently.
          *completed = sequence;
        })) {
      queued_input_sequence_ = sequence;
    }
  }

  not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread_;
  not_null_shared_ptr_t<std::atomic<bool>> run_loop_callbacks_active_ = std::make_shared<std::atomic<bool>>(true);
  iokit_hid_device hid_device_;
  parameters parameters_;

  std::optional<IOOptionBits> requested_open_options_;
  uint64_t requested_open_options_generation_{0};
  std::optional<IOOptionBits> current_open_options_;
  std::optional<uint64_t> close_input_fence_;
  // Only the device run loop assigns sequence numbers. The dispatcher
  // acknowledges delivery in the order the callbacks were queued.
  uint64_t queued_input_sequence_{0};
  not_null_shared_ptr_t<std::atomic<uint64_t>> completed_input_sequence_ = std::make_shared<std::atomic<uint64_t>>(0);
  mutable std::mutex open_options_mutex_;
  iokit_return last_open_error_{kIOReturnSuccess};
  // Maximum number of values in the IOKit queue. Guarded stops use the same
  // limit per drain so a steady stream of input cannot keep a drain running.
  static constexpr size_t input_values_queue_capacity_ = 1024;
  cf::cf_ptr<IOHIDQueueRef> input_values_queue_;
  std::vector<uint8_t> input_report_buffer_;

  // Construct after potentially throwing members; destruction requires detach.
  dispatcher::extra::timer open_timer_{*this};
};
} // namespace pqrs::osx
