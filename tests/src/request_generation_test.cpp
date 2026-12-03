#include <IOKit/hid/IOHIDDevice.h>
#include <atomic>
#include <boost/ut.hpp>
#include <future>

namespace {
std::atomic<int> open_count{0};
std::atomic<int> close_count{0};
// Only the device run loop registers and invokes this callback.
IOHIDReportCallback report_callback = nullptr;
void* report_context = nullptr;

IOReturn fake_open(IOHIDDeviceRef, IOOptionBits) {
  ++open_count;
  return kIOReturnSuccess;
}

IOReturn fake_close(IOHIDDeviceRef, IOOptionBits) {
  ++close_count;
  return kIOReturnSuccess;
}

io_service_t fake_get_service(IOHIDDeviceRef) {
  return IO_OBJECT_NULL;
}

void fake_schedule(IOHIDDeviceRef, CFRunLoopRef, CFStringRef) {}
void fake_register_removal(IOHIDDeviceRef, IOHIDCallback, void*) {}

void fake_register_input_report(IOHIDDeviceRef, uint8_t*, CFIndex, IOHIDReportCallback callback, void* context) {
  report_callback = callback;
  report_context = context;
}

void deliver_report(IOHIDDeviceRef device, uint32_t report_id) {
  uint8_t report = 0;
  if (report_callback) {
    report_callback(report_context, kIOReturnSuccess, device, kIOHIDReportTypeInput, report_id, &report, 1);
  }
}
} // namespace

// Replace IOKit operations only in this test executable. The dispatcher and
// run loop are real, but the test never opens a hardware device.
#define IOHIDDeviceOpen fake_open
#define IOHIDDeviceClose fake_close
#define IOHIDDeviceGetService fake_get_service
#define IOHIDDeviceScheduleWithRunLoop fake_schedule
#define IOHIDDeviceUnscheduleFromRunLoop fake_schedule
#define IOHIDDeviceRegisterRemovalCallback fake_register_removal
#define IOHIDDeviceRegisterInputReportCallback fake_register_input_report
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;
  using namespace std::chrono_literals;
  using monitor = pqrs::osx::iokit_hid_device_events_monitor;

  auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
  auto run_loop = std::make_shared<pqrs::cf::run_loop_thread>();
  // Only CFRetain and CFRelease see this placeholder outside the fake functions.
  auto device = reinterpret_cast<IOHIDDeviceRef>(const_cast<void*>(static_cast<const void*>(CFSTR("mock device"))));

  "stop requested during can_open supersedes the open"_test = [&] {
    const auto opens_before = open_count.load();
    auto completed = std::make_shared<std::promise<void>>();
    auto done = completed->get_future();
    monitor* active_monitor = nullptr;
    monitor::parameters parameters{.observe_input_values = false};
    parameters.can_open = [&](IOOptionBits) {
      active_monitor->async_stop();
      run_loop->enqueue(^{ completed->set_value(); });
      return true;
    };
    monitor device_monitor(dispatcher, run_loop, device, parameters);
    active_monitor = &device_monitor;

    device_monitor.async_start(kIOHIDOptionsTypeSeizeDevice, 100ms);
    expect(done.wait_for(5s) == std::future_status::ready);
    expect(open_count.load() == opens_before);
    expect(!device_monitor.seized());
  };

  "start requested during can_close supersedes the close"_test = [&] {
    const auto opens_before = open_count.load();
    const auto closes_before = close_count.load();
    std::promise<monitor::stop_result> completion;
    auto result = completion.get_future();
    std::promise<void> started;
    auto did_start = started.get_future();
    monitor device_monitor(dispatcher, run_loop, device, {.observe_input_values = false});
    auto started_connection = device_monitor.started.connect([&](const auto&) { started.set_value(); });

    device_monitor.async_start(kIOHIDOptionsTypeSeizeDevice, 100ms);
    if (!expect(did_start.wait_for(5s) == std::future_status::ready)) {
      return;
    }
    started_connection.disconnect();

    device_monitor.async_try_stop(
        [&] {
          device_monitor.async_start(kIOHIDOptionsTypeSeizeDevice, 100ms);
          return false;
        },
        [&](auto value) { completion.set_value(value); });
    if (expect(result.wait_for(5s) == std::future_status::ready)) {
      expect(result.get() == monitor::stop_result::superseded);
    }
    expect(close_count.load() == closes_before);
    expect(open_count.load() == opens_before + 1);
    expect(device_monitor.seized());
  };

  "a deferred seize keeps the existing observation open"_test = [&] {
    auto observed = std::make_shared<std::promise<void>>();
    auto did_observe = observed->get_future();
    auto deferred = std::make_shared<std::promise<void>>();
    auto did_defer = deferred->get_future();
    const auto closes_before = close_count.load();
    bool marked_deferred = false;
    monitor::parameters parameters{.observe_input_values = false};
    parameters.can_open = [&](IOOptionBits options) {
      if (!(options & kIOHIDOptionsTypeSeizeDevice)) {
        return true;
      }
      if (!std::exchange(marked_deferred, true)) {
        run_loop->enqueue(^{ deferred->set_value(); });
      }
      return false;
    };
    monitor device_monitor(dispatcher, run_loop, device, parameters);
    auto connection = device_monitor.started.connect([&](const auto&) { observed->set_value(); });
    device_monitor.async_start(kIOHIDOptionsTypeNone, 100ms);
    if (!expect(did_observe.wait_for(5s) == std::future_status::ready)) {
      return;
    }
    connection.disconnect();

    device_monitor.async_start(kIOHIDOptionsTypeSeizeDevice, 100ms);
    expect(did_defer.wait_for(5s) == std::future_status::ready);
    expect(close_count.load() == closes_before);
  };

  "guarded stop waits for its first batch without waiting for later reports"_test = [&] {
    const auto closes_before = close_count.load();
    std::promise<void> started;
    auto did_start = started.get_future();
    std::promise<void> first_report_entered;
    auto first_report_seen = first_report_entered.get_future();
    std::promise<void> second_report_entered;
    auto second_report_seen = second_report_entered.get_future();
    std::promise<void> release_first_report;
    auto first_report_can_finish = release_first_report.get_future();
    std::promise<void> release_second_report;
    auto second_report_can_finish = release_second_report.get_future();
    std::atomic<bool> first_report_seized{false};
    std::atomic<bool> presses_released{false};
    std::atomic<int> close_checks{0};
    std::vector<monitor::stop_result> stop_results;
    std::promise<void> completed;
    auto did_complete = completed.get_future();
    monitor device_monitor(dispatcher, run_loop, device, {.observe_input_values = false, .observe_input_reports = true});
    device_monitor.started.connect([&](const auto&) { started.set_value(); });
    device_monitor.input_report_arrived.connect([&](const auto& input) {
      if (input.report_id == 1) {
        first_report_seized = input.seized;
        first_report_entered.set_value();
        first_report_can_finish.wait_for(10s);
      } else if (input.report_id == 2) {
        second_report_entered.set_value();
        second_report_can_finish.wait_for(10s);
      }
    });
    device_monitor.async_start(kIOHIDOptionsTypeSeizeDevice, 100ms);
    if (!expect(did_start.wait_for(5s) == std::future_status::ready)) {
      return;
    }

    const auto try_close = [&] {
      device_monitor.async_try_stop(
          [&] {
            ++close_checks;
            return presses_released.load();
          },
          [&](auto result) {
            stop_results.push_back(result);
            if (stop_results.size() == 3) {
              completed.set_value();
            }
          });
      auto completed = std::make_shared<std::promise<void>>();
      auto done = completed->get_future();
      run_loop->enqueue(^{ completed->set_value(); });
      return done.wait_for(5s) == std::future_status::ready;
    };

    run_loop->enqueue(^{ deliver_report(device, 1); });
    expect(first_report_seen.wait_for(5s) == std::future_status::ready);
    expect(first_report_seized.load());
    expect(try_close());
    expect(close_checks.load() == 0);
    expect(close_count.load() == closes_before);

    run_loop->enqueue(^{ deliver_report(device, 2); });
    release_first_report.set_value();
    expect(second_report_seen.wait_for(5s) == std::future_status::ready);

    expect(try_close());
    expect(close_checks.load() == 1);
    expect(close_count.load() == closes_before);

    presses_released = true;
    expect(try_close());
    expect(close_checks.load() == 2);
    expect(close_count.load() == closes_before + 1);
    release_second_report.set_value();
    if (expect(did_complete.wait_for(5s) == std::future_status::ready)) {
      expect(stop_results == std::vector{
                                 monitor::stop_result::deferred,
                                 monitor::stop_result::deferred,
                                 monitor::stop_result::stopped,
                             });
    }
  };

  "lifecycle notifications retain the open mode after closing"_test = [&] {
    pqrs::dispatcher::extra::dispatcher_client gate(dispatcher);
    std::promise<void> release_gate;
    auto can_dispatch = release_gate.get_future();
    auto closed = std::make_shared<std::promise<void>>();
    auto did_close = closed->get_future();
    std::promise<monitor::started_event> started;
    auto started_event = started.get_future();
    std::promise<monitor::stopped_event> stopped;
    auto stopped_event = stopped.get_future();
    monitor* active_monitor = nullptr;
    monitor device_monitor(dispatcher, run_loop, device,
                           {.observe_input_values = false,
                            .observe_input_reports = true,
                            .input_report_filter_started = [&] {
                              gate.enqueue_to_dispatcher([&] { can_dispatch.wait_for(10s); });
                              active_monitor->async_stop();
                              run_loop->enqueue(^{ closed->set_value(); });
                            }});
    active_monitor = &device_monitor;
    device_monitor.started.connect([&](const auto& event) { started.set_value(event); });
    device_monitor.stopped.connect([&](const auto& event) { stopped.set_value(event); });

    device_monitor.async_start(kIOHIDOptionsTypeSeizeDevice, 100ms);
    expect(did_close.wait_for(5s) == std::future_status::ready);
    expect(!device_monitor.seized());
    release_gate.set_value();
    if (expect(started_event.wait_for(5s) == std::future_status::ready)) {
      expect(started_event.get().open_options == kIOHIDOptionsTypeSeizeDevice);
    }
    if (expect(stopped_event.wait_for(5s) == std::future_status::ready)) {
      const auto event = stopped_event.get();
      expect(event.previous_open_options == kIOHIDOptionsTypeSeizeDevice);
      expect(event.reason == monitor::stop_reason::requested);
    }
    gate.detach_from_dispatcher();
  };

  "trying to stop an idle monitor reports stopped without a signal"_test = [&] {
    std::promise<monitor::stop_result> completion;
    auto result = completion.get_future();
    bool signal_emitted = false;
    bool on_dispatcher = false;
    monitor device_monitor(dispatcher, run_loop, device, {.observe_input_values = false});
    device_monitor.stopped.connect([&](const auto&) { signal_emitted = true; });

    device_monitor.async_try_stop([] { return false; }, [&](auto value) {
      on_dispatcher = device_monitor.dispatcher_thread();
      completion.set_value(value); });
    if (expect(result.wait_for(5s) == std::future_status::ready)) {
      expect(result.get() == monitor::stop_result::stopped);
      expect(on_dispatcher);
      expect(!signal_emitted);
    }
  };

  "destroying the monitor on the device run loop cancels queued starts and stops"_test = [&] {
    const auto opens_before = open_count.load();
    const auto closes_before = close_count.load();
    auto completed = std::make_shared<std::promise<void>>();
    auto done = completed->get_future();
    auto stop_completed = std::make_shared<std::atomic<bool>>(false);

    run_loop->enqueue(^{
      auto device_monitor = std::make_unique<monitor>(dispatcher, run_loop, device,
                                                      monitor::parameters{.observe_input_values = false});
      device_monitor->async_start(kIOHIDOptionsTypeNone, 100ms);
      device_monitor->async_try_stop([] { return true; },
                                     [stop_completed](auto) { *stop_completed = true; });
      device_monitor.reset();
      // This block runs after both queued monitor callbacks have been visited.
      run_loop->enqueue(^{ completed->set_value(); });
    });

    if (expect(done.wait_for(5s) == std::future_status::ready)) {
      expect(open_count.load() == opens_before);
      expect(close_count.load() == closes_before);
      expect(!stop_completed->load());
    }
  };

  run_loop->terminate();
  dispatcher->terminate();
}
