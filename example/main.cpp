#include <IOKit/hid/IOHIDElement.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <IOKit/hid/IOHIDValue.h>
#include <csignal>
#include <functional>
#include <future>
#include <iomanip>
#include <memory>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>
#include <pqrs/osx/iokit_hid_manager.hpp>
#include <sstream>
#include <string_view>

namespace {
auto global_wait = pqrs::make_thread_wait();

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
  std::signal(SIGINT, [](int) {
    global_wait->notify();
  });

  auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source,
                                                                   execute_with_autorelease_pool);
  auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>(pqrs::cf::run_loop_thread::failure_policy::abort,
                                                                     execute_with_autorelease_pool);

  using monitor = pqrs::osx::iokit_hid_device_events_monitor;
  std::unordered_map<pqrs::osx::iokit_registry_entry_id::value_t, pqrs::not_null_shared_ptr_t<monitor>> monitors;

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

  auto hid_manager = std::make_unique<pqrs::osx::iokit_hid_manager>(dispatcher,
                                                                    run_loop_thread,
                                                                    matching_dictionaries);

  hid_manager->device_matched.connect([dispatcher, run_loop_thread, &monitors](auto&& registry_entry_id, auto&& device_ptr) {
    if (device_ptr) {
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

      auto m = std::make_shared<monitor>(
          dispatcher,
          run_loop_thread,
          *device_ptr,
          // The default observes input values only. Set both observation flags
          // to true to receive both input_values_arrived and input_report_arrived.
          // Set observe_input_values to false for input reports only.
          monitor::parameters{
              .observe_input_values = true,
              .observe_input_reports = true,
              .input_report_filter = [](auto report_id, auto) {
                return report_id == 1;
              },
          });
      monitors.insert_or_assign(registry_entry_id, m);

      m->started.connect([registry_entry_id](const auto& event) {
        std::cout << "started " << registry_entry_id
                  << " connection:" << event.opened.id
                  << " seized:" << event.opened.seized()
                  << std::endl;
      });

      m->stopped.connect([registry_entry_id](const auto& event) {
        std::cout << "stopped " << registry_entry_id
                  << " connection:" << event.closed.id << std::endl;
      });

      m->input_values_arrived.connect([](const auto& input) {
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
      });

      m->input_report_arrived.connect([](const auto& input) {
        std::cout << "input_report:"
                  << input.report_id
                  << " (" << input.report.size() << " bytes)"
                  << " time_stamp:" << input.time_stamp
                  << " seized:" << input.source.seized()
                  << std::endl;
      });

      m->error_occurred.connect([](auto&& message, auto&& iokit_return) {
        std::cerr << "error_occurred " << message << " " << iokit_return << std::endl;
      });

      m->async_start(kIOHIDOptionsTypeNone,
                     std::chrono::milliseconds(3000));
    }
  });

  hid_manager->device_terminated.connect([&monitors](auto&& registry_entry_id) {
    std::cout << "device_terminated registry_entry_id:" << registry_entry_id << std::endl;
    monitors.erase(registry_entry_id);
  });

  hid_manager->error_occurred.connect([](auto&& message, auto&& iokit_return) {
    std::cerr << "error_occurred " << message << " " << iokit_return << std::endl;
  });

  hid_manager->async_start();

  // ============================================================

  global_wait->wait_notice();

  // ============================================================

  hid_manager = nullptr;

  std::vector<std::future<void>> shutdowns;
  for (const auto& [registry_entry_id, m] : monitors) {
    auto done = std::make_shared<std::promise<void>>();
    shutdowns.push_back(done->get_future());
    m->async_shutdown([done, registry_entry_id](const monitor::request_result& result) {
      if (result.error) {
        std::cerr << "shutdown " << registry_entry_id << " " << *result.error << std::endl;
      }
      done->set_value();
    });
  }
  for (auto& shutdown : shutdowns) {
    shutdown.get();
  }
  monitors.clear();

  run_loop_thread->terminate();
  run_loop_thread = nullptr;

  dispatcher->terminate();
  dispatcher = nullptr;

  std::cout << "finished" << std::endl;

  return 0;
}
