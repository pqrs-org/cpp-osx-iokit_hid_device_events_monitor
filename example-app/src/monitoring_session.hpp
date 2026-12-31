#pragma once

#include <IOKit/hid/IOHIDElement.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <IOKit/hid/IOHIDValue.h>
#include <deque>
#include <memory>
#include <mutex>
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>
#include <pqrs/osx/iokit_hid_manager.hpp>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hid_monitor_example {
// Native and dispatcher callbacks only write this bounded buffer. AppKit drains
// it on the main thread, avoiding a main-queue block for every input event.
class event_log final {
public:
  void append(std::string message) {
    std::lock_guard lock(mutex_);
    if (message.size() > maximum_bytes_) {
      ++discarded_;
      return;
    }
    while (!messages_.empty() && (messages_.size() == capacity_ || bytes_ + message.size() > maximum_bytes_)) {
      bytes_ -= messages_.front().size();
      messages_.pop_front();
      ++discarded_;
    }
    bytes_ += message.size();
    messages_.push_back(std::move(message));
  }

  [[nodiscard]] std::deque<std::string> drain() {
    std::lock_guard lock(mutex_);
    auto messages = std::exchange(messages_, {});
    bytes_ = 0;
    if (discarded_) {
      messages.push_front("Skipped " + std::to_string(std::exchange(discarded_,
                                                                    0)) +
                          " older log entries.");
    }
    return messages;
  }

private:
  static constexpr std::size_t capacity_ = 500;
  static constexpr std::size_t maximum_bytes_ = 1024 * 1024;
  std::mutex mutex_;
  std::deque<std::string> messages_;
  std::size_t discarded_{0};
  std::size_t bytes_{0};
};

// Construction and cleanup are serialized with device discovery on the
// dispatcher. Callbacks never synchronously use AppKit or the main queue.
class monitoring_session final : public pqrs::dispatcher::dispatcher_client {
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard guard_{*this};

public:
  monitoring_session(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher,
                     pqrs::not_null_shared_ptr_t<event_log> log,
                     bool values,
                     bool reports)
      : dispatcher_client(std::move(dispatcher)),
        log_(std::move(log)) {
    guard_.initialize([&] {
      if (!enqueue_to_dispatcher([this, values, reports] {
            start(values,
                  reports);
          })) {
        throw std::runtime_error("Dispatcher is unavailable");
      }
    });
  }

  ~monitoring_session() override {
    detach_from_dispatcher([this] {
      // Stop discovery callbacks before clearing the map they access. Monitor
      // destruction then waits for native cleanup and input delivery to finish.
      manager_.reset();
      monitors_.clear();
    });
  }

private:
  using monitor = pqrs::osx::iokit_hid_device_events_monitor;
  using registry_id = pqrs::osx::iokit_registry_entry_id::value_t;

  void start(bool values, bool reports) {
    using manager = pqrs::osx::iokit_hid_manager;
    auto result = manager::make({
        .dispatcher = weak_dispatcher_,
        .matching_dictionaries = {
            manager::make_matching_dictionary(pqrs::hid::usage_page::generic_desktop,
                                              pqrs::hid::usage::generic_desktop::keyboard),
            manager::make_matching_dictionary(pqrs::hid::usage_page::generic_desktop,
                                              pqrs::hid::usage::generic_desktop::mouse),
            manager::make_matching_dictionary(pqrs::hid::usage_page::generic_desktop,
                                              pqrs::hid::usage::generic_desktop::pointer),
        },
        .handlers = {
            .device_matched = [this, values, reports](auto id,
                                                      const auto& device) {
              if (device) { add_device(id,
                                       *device,
                                       values,
                                       reports); }
            },
            .device_terminated = [this](auto id) {
              log_->append("Device removed: " + device_name(id));
              monitors_.erase(id);
            },
            .error_occurred = [log = log_](const auto& message,
                                           auto code) {
              std::ostringstream line;
              line << message << ": " << code;
              log->append(line.str());
            },
        },
    });
    if (result) {
      manager_ = std::move(*result);
      log_->append("Watching keyboards, mice and pointers (shared access).");
    } else {
      log_->append("HID manager creation failed: " + std::string(manager::make_error_message(result.error())));
    }
  }

  static std::string device_name(registry_id id) {
    std::ostringstream text;
    text << id;
    return text.str();
  }

  void add_device(registry_id id, IOHIDDeviceRef device, bool values, bool reports) {
    const auto name = device_name(id);
    log_->append("Device matched: " + name);
    auto hid_device = pqrs::osx::iokit_hid_device(device);
    if (auto product = hid_device.find_string_property(CFSTR(kIOHIDProductKey))) {
      log_->append("  Product: " + *product);
    }
    monitors_.erase(id);
    auto result = monitor::make({
        .dispatcher = weak_dispatcher_,
        .device = device,
        .options = {.observe_input_values = values,
                    .observe_input_reports = reports},
        .handlers = {
            .started = [log = log_, name](const auto&) {
              log->append("Started: " + name);
            },
            .stopped = [log = log_, name](const auto&) {
              log->append("Stopped: " + name);
            },
            .input_values_arrived = [log = log_, name](const auto& input) {
              std::ostringstream line;
              line << "Values " << name << ":";
              for (const auto& value : *input.values) {
                if (auto element = IOHIDValueGetElement(*value)) {
                  line << " [" << IOHIDElementGetUsagePage(element) << "," << IOHIDElementGetUsage(element)
                       << "]=" << IOHIDValueGetIntegerValue(*value);
                }
              }
              log->append(line.str());
            },
            .input_report_arrived = [log = log_, name](const auto& input) {
              std::ostringstream line;
              line << "Report " << name << ": id=" << input.report_id << " bytes=" << input.report->size()
                   << " timestamp=" << input.time_stamp;
              log->append(line.str());
            },
            .error_occurred = [log = log_, name](const auto& error) {
              std::ostringstream line;
              line << "Error " << name << ": " << error.message() << " " << error.code;
              log->append(line.str());
            },
        },
    });
    if (result) {
      monitors_.insert_or_assign(id,
                                 std::move(*result));
    } else {
      log_->append("Monitor creation failed: " + std::string(monitor::make_error_message(result.error())));
    }
  }

  const pqrs::not_null_shared_ptr_t<event_log> log_;
  std::unique_ptr<pqrs::osx::iokit_hid_manager> manager_;
  std::unordered_map<registry_id, std::unique_ptr<monitor>> monitors_;
};
} // namespace hid_monitor_example
