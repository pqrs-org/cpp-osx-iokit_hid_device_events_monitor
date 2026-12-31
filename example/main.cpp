#include <IOKit/hid/IOHIDElement.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <IOKit/hid/IOHIDValue.h>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <iomanip>
#include <memory>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>
#include <pqrs/osx/iokit_hid_manager.hpp>
#include <pqrs/osx/iokit_service_monitor.hpp>
#include <pthread.h>
#include <sstream>
#include <string_view>
#include <utility>

namespace {
std::string escape_device_name(std::string_view name) {
  std::ostringstream escaped;
  escaped << std::hex << std::setfill('0');
  for (unsigned char byte : name) {
    // Preserve UTF-8 text while escaping terminal controls and backslashes.
    if (byte < 0x20 || byte == 0x7f) {
      escaped << "\\x" << std::setw(2) << static_cast<unsigned int>(byte);
    } else if (byte == '\\') {
      escaped << "\\\\";
    } else {
      escaped << byte;
    }
  }
  return escaped.str();
}

void execute_with_autorelease_pool(const std::function<void()>& function) {
  pqrs::osx::autorelease_pool::scoped_autorelease_pool pool;
  function();
}
} // namespace

int main() {
  // Workers inherit this mask. The main thread receives SIGINT with sigwait.
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals,
            SIGINT);
  if (const auto error = pthread_sigmask(SIG_BLOCK,
                                         &signals,
                                         nullptr);
      error != 0) {
    std::cerr << "pthread_sigmask failed: " << std::strerror(error) << std::endl;
    return EXIT_FAILURE;
  }

  auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source,
                                                                   execute_with_autorelease_pool);
  using monitor = pqrs::osx::iokit_hid_device_events_monitor;
  monitor::initialize_shared_run_loop_thread(pqrs::cf::run_loop_thread::failure_policy::abort);
  pqrs::osx::iokit_service_monitor::initialize_shared_run_loop_thread(
      pqrs::cf::run_loop_thread::failure_policy::abort);

  std::unordered_map<pqrs::osx::iokit_registry_entry_id::value_t, std::unique_ptr<monitor>> monitors;

  std::vector<pqrs::cf::cf_ptr<CFDictionaryRef>> matching_dictionaries{
      pqrs::osx::iokit_hid_manager::make_matching_dictionary(
          pqrs::hid::usage_page::generic_desktop,
          pqrs::hid::usage::generic_desktop::keyboard),

      pqrs::osx::iokit_hid_manager::make_matching_dictionary(
          pqrs::hid::usage_page::generic_desktop,
          pqrs::hid::usage::generic_desktop::mouse),

      pqrs::osx::iokit_hid_manager::make_matching_dictionary(
          pqrs::hid::usage_page::generic_desktop,
          pqrs::hid::usage::generic_desktop::pointer),
  };

  auto on_device_matched = [dispatcher, &monitors](auto registry_entry_id,
                                                   const auto& device_ptr) {
    if (!device_ptr) {
      return;
    }
    auto hid_device = pqrs::osx::iokit_hid_device(*device_ptr);
    std::cout << "device_matched registry_entry_id:" << registry_entry_id << std::endl;
    if (auto manufacturer = hid_device.find_string_property(CFSTR(kIOHIDManufacturerKey))) {
      std::cout << "  manufacturer:" << escape_device_name(*manufacturer) << std::endl;
    }
    if (auto product = hid_device.find_string_property(CFSTR(kIOHIDProductKey))) {
      std::cout << "  product:" << escape_device_name(*product) << std::endl;
    }
    if (auto vendor_id = hid_device.find_int64_property(CFSTR(kIOHIDVendorIDKey))) {
      std::cout << "  vendor_id:" << *vendor_id << std::endl;
    }
    if (auto product_id = hid_device.find_int64_property(CFSTR(kIOHIDProductIDKey))) {
      std::cout << "  product_id:" << *product_id << std::endl;
    }

    monitors.erase(registry_entry_id);
    auto result = monitor::make({
        .dispatcher = dispatcher,
        .device = *device_ptr,
        // The default observes input values only. Set both observation flags
        // to true to receive both input_values_arrived and input_report_arrived.
        // Set observe_input_values to false for input reports only.
        .options = {
            .observe_input_values = true,
            .observe_input_reports = true,
            .input_report_filter = [](auto report_id,
                                      auto) {
              return report_id == 1;
            },
        },
        .handlers = {
            .started = [registry_entry_id](const auto& event) {
              std::cout << "started " << registry_entry_id
                        << " seized:" << event.opened.seized()
                        << std::endl;
            },
            .stopped = [registry_entry_id](const auto&) {
              std::cout << "stopped " << registry_entry_id << std::endl;
            },
            .input_values_arrived = [](const auto& input) {
              for (const auto& value_ptr : *input.values) {
                if (auto e = IOHIDValueGetElement(*value_ptr)) {
                  std::cout << "value:"
                            << IOHIDElementGetUsagePage(e) << "," << IOHIDElementGetUsage(e)
                            << " " << IOHIDValueGetIntegerValue(*value_ptr)
                            << " (" << CFGetRetainCount(*value_ptr) << ")"
                            << " seized:" << input.source.seized()
                            << std::endl;
                }
              }
            },
            .input_report_arrived = [](const auto& input) {
              std::cout << "input_report:"
                        << input.report_id
                        << " (" << input.report->size() << " bytes)"
                        << " time_stamp:" << input.time_stamp
                        << " seized:" << input.source.seized()
                        << std::endl;
            },
            .error_occurred = [](const auto& error) {
              std::cerr << "error_occurred " << error.message() << " " << error.code << std::endl;
            },
        },
    });
    if (!result) {
      std::cerr << "Failed to create HID input monitor for " << registry_entry_id << ": "
                << monitor::make_error_message(result.error()) << std::endl;
      return;
    }
    monitors.insert_or_assign(registry_entry_id,
                              std::move(*result));
  };

  pqrs::osx::iokit_hid_manager::handlers callbacks{
      .device_matched = std::move(on_device_matched),
      .device_terminated = [&monitors](auto registry_entry_id) {
        std::cout << "device_terminated registry_entry_id:" << registry_entry_id << std::endl;
        monitors.erase(registry_entry_id);
      },
      .error_occurred = [](const auto& message,
                           auto iokit_return) {
        std::cerr << "error_occurred " << message << " " << iokit_return << std::endl;
      },
  };

  auto manager_result = pqrs::osx::iokit_hid_manager::make({
      .dispatcher = dispatcher,
      .matching_dictionaries = matching_dictionaries,
      .handlers = std::move(callbacks),
  });
  if (!manager_result) {
    std::cerr << "Failed to create the HID manager: "
              << pqrs::osx::iokit_hid_manager::make_error_message(manager_result.error()) << std::endl;
    monitor::terminate_shared_run_loop_thread();
    dispatcher->terminate();
    pqrs::osx::iokit_service_monitor::terminate_shared_run_loop_thread();
    return EXIT_FAILURE;
  }

  auto hid_manager = std::move(*manager_result);

  // ============================================================

  int received_signal = 0;
  const auto wait_error = sigwait(&signals,
                                  &received_signal);
  if (wait_error != 0) {
    std::cerr << "sigwait failed: " << std::strerror(wait_error) << std::endl;
  }

  // ============================================================

  // Destruction disables manager callbacks and waits for a running callback.
  // No callback can modify monitors after this returns.
  hid_manager = nullptr;

  monitors.clear();

  monitor::terminate_shared_run_loop_thread();

  dispatcher->terminate();
  dispatcher = nullptr;
  pqrs::osx::iokit_service_monitor::terminate_shared_run_loop_thread();

  std::cout << "finished" << std::endl;

  return wait_error == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
