#include <boost/ut.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>
#include <pqrs/thread_wait.hpp>
#include <stdexcept>

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "constructor filter copy exception"_test = [] {
    struct throwing_filter {
      throwing_filter() = default;
      throwing_filter(const throwing_filter&) {
        throw std::runtime_error("filter copy failed");
      }
      throwing_filter(throwing_filter&&) = default;
      bool operator()(uint32_t, std::span<const uint8_t>) const {
        return true;
      }
    };
    auto source = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(source);
    using monitor_type = pqrs::osx::iokit_hid_device_events_monitor;
    monitor_type::initialize_shared_run_loop_thread(pqrs::cf::run_loop_thread::failure_policy::abort);
    pqrs::osx::iokit_hid_device_events_monitor::parameters parameters;
    parameters.input_report_filter = throwing_filter{};
    expect(throws<std::runtime_error>([&] {
      monitor_type monitor(dispatcher, nullptr, parameters);
    }));
    monitor_type::terminate_shared_run_loop_thread();
  };

  "iokit_hid_device_events_monitor"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
    using monitor_type = pqrs::osx::iokit_hid_device_events_monitor;
    monitor_type::initialize_shared_run_loop_thread(pqrs::cf::run_loop_thread::failure_policy::abort);
    std::shared_ptr<pqrs::cf::run_loop_thread> run_loop_thread;
    {
      auto lease = pqrs::osx::detail::iokit_hid_device_events_monitor_shared_run_loop_thread::instance().acquire();
      run_loop_thread = lease.thread();
    }

    // Observe input values only.
    auto monitor = std::make_unique<monitor_type>(dispatcher, nullptr);
    expect(!monitor->seized());
    monitor = nullptr;

    // Observe input reports only.
    monitor = std::make_unique<monitor_type>(
        dispatcher,
        nullptr,
        pqrs::osx::iokit_hid_device_events_monitor::parameters{
            .observe_input_values = false,
            .observe_input_reports = true,
            .input_report_filter = [](auto, auto) {
              return true;
            },
        });
    expect(!monitor->seized());

    monitor = nullptr;

    // Observe both input values and input reports.
    monitor = std::make_unique<monitor_type>(
        dispatcher,
        nullptr,
        pqrs::osx::iokit_hid_device_events_monitor::parameters{
            .observe_input_values = true,
            .observe_input_reports = true,
        });
    expect(!monitor->seized());

    using submission = pqrs::osx::iokit_hid_device_events_monitor::submission_status;
    expect(monitor->async_start(kIOHIDOptionsTypeNone, std::chrono::milliseconds(3000)) == submission::accepted);
    expect(monitor->async_stop() == submission::accepted);
    expect(!monitor->seized());

    monitor = nullptr;

    {
      auto wait = pqrs::make_thread_wait();

      run_loop_thread->enqueue(^{
        auto monitor = std::make_unique<monitor_type>(dispatcher, nullptr);
        monitor = nullptr;
        wait->notify();
      });

      wait->wait_notice();
    }

    monitor_type::terminate_shared_run_loop_thread();
    run_loop_thread = nullptr;

    dispatcher->terminate();
    dispatcher = nullptr;
  };

  return 0;
}
