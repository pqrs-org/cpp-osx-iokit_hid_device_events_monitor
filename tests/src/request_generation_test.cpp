#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDQueue.h>
#include <IOKit/hid/IOHIDValue.h>
#include <atomic>
#include <boost/ut.hpp>
#include <functional>
#include <future>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace {
using namespace std::chrono_literals;

struct fake_iokit final {
  std::atomic<int> opens{0};
  std::atomic<int> closes{0};
  std::atomic<int> schedules{0};
  std::atomic<int> unschedules{0};
  std::atomic<int> queue_creates{0};
  std::atomic<int> queue_starts{0};
  std::atomic<int> queue_unschedules{0};
  std::atomic<int> queue_reads{0};
  std::atomic<bool> fail_queue_create{false};
  std::atomic<IOReturn> open_result{kIOReturnSuccess};
  std::atomic<IOReturn> close_result{kIOReturnSuccess};
  std::atomic<bool> native_open{false};
  std::atomic<IOOptionBits> last_close_options{kIOHIDOptionsTypeNone};
  std::function<void()> on_open;
  std::function<void()> on_close;
  IOHIDCallback removal_callback{nullptr};
  void* removal_context{nullptr};
  IOHIDCallback values_callback{nullptr};
  void* values_context{nullptr};
  IOHIDReportCallback report_callback{nullptr};
  void* report_context{nullptr};
  uint8_t* native_report_buffer{nullptr};
  CFIndex native_report_length{0};
  size_t values_remaining{0};
  CFIndex value_length{1};
  int64_t max_input_report_size{0};

  void remove() const {
    if (removal_callback) {
      removal_callback(removal_context, kIOReturnSuccess, nullptr);
    }
  }

  void report(uint32_t id, IOReturn result = kIOReturnSuccess, uint8_t byte = 42) const {
    if (report_callback) {
      report_callback(report_context, result, nullptr, kIOHIDReportTypeInput, id, &byte, 1);
    }
  }
};

fake_iokit* backend;

IOReturn fake_open(IOHIDDeviceRef, IOOptionBits) {
  ++backend->opens;
  const auto result = backend->open_result.load();
  if (result == kIOReturnSuccess || result == kIOReturnExclusiveAccess) {
    backend->native_open = true;
  }
  if (backend->on_open) {
    backend->on_open();
  }
  return result;
}

IOReturn fake_close(IOHIDDeviceRef, IOOptionBits options) {
  ++backend->closes;
  backend->last_close_options = options;
  const auto result = backend->close_result.load();
  if (result == kIOReturnSuccess || result == kIOReturnNotOpen ||
      result == kIOReturnNoDevice || result == kIOReturnNotAttached) {
    backend->native_open = false;
  }
  if (backend->on_close) {
    backend->on_close();
  }
  return result;
}

io_service_t fake_get_service(IOHIDDeviceRef) {
  return backend->max_input_report_size > 0 ? 1 : IO_OBJECT_NULL;
}

kern_return_t fake_retain_or_release(io_object_t) { return KERN_SUCCESS; }

CFTypeRef fake_registry_property(io_registry_entry_t, CFStringRef key, CFAllocatorRef, IOOptionBits) {
  if (CFEqual(key, CFSTR(kIOHIDMaxInputReportSizeKey))) {
    return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &backend->max_input_report_size);
  }
  return nullptr;
}

void fake_schedule(IOHIDDeviceRef, CFRunLoopRef, CFStringRef) { ++backend->schedules; }

void fake_unschedule(IOHIDDeviceRef, CFRunLoopRef, CFStringRef) { ++backend->unschedules; }

void fake_register_removal(IOHIDDeviceRef, IOHIDCallback callback, void* context) {
  if (callback || context == backend->removal_context) {
    backend->removal_callback = callback;
    backend->removal_context = callback ? context : nullptr;
  }
}

void fake_register_report(IOHIDDeviceRef, uint8_t* buffer, CFIndex length, IOHIDReportCallback callback, void* context) {
  // IOKit uses the context to remove callbacks. Only registration changes
  // the buffer used by the underlying device interface.
  if (callback) {
    backend->report_callback = callback;
    backend->report_context = context;
    backend->native_report_buffer = buffer;
    backend->native_report_length = length;
  } else if (context == backend->report_context) {
    backend->report_callback = nullptr;
    backend->report_context = nullptr;
  }
}

CFArrayRef fake_copy_elements(IOHIDDeviceRef, CFDictionaryRef, IOOptionBits) { return nullptr; }

IOHIDQueueRef fake_queue_create(CFAllocatorRef, IOHIDDeviceRef, CFIndex, IOOptionBits) {
  ++backend->queue_creates;
  if (backend->fail_queue_create) {
    return nullptr;
  }
  return reinterpret_cast<IOHIDQueueRef>(const_cast<void*>(CFRetain(CFSTR("mock queue"))));
}

void fake_queue_register(IOHIDQueueRef, IOHIDCallback callback, void* context) {
  backend->values_callback = callback;
  backend->values_context = context;
}

void fake_queue_schedule(IOHIDQueueRef, CFRunLoopRef, CFStringRef) {}

void fake_queue_unschedule(IOHIDQueueRef, CFRunLoopRef, CFStringRef) {
  ++backend->queue_unschedules;
  backend->values_callback = nullptr;
  backend->values_context = nullptr;
}

void fake_queue_start(IOHIDQueueRef) { ++backend->queue_starts; }

void fake_queue_stop(IOHIDQueueRef) {}

CFIndex fake_value_length(IOHIDValueRef) { return backend->value_length; }

IOHIDValueRef fake_queue_next(IOHIDQueueRef, CFTimeInterval) {
  if (backend->values_remaining == 0) {
    return nullptr;
  }
  --backend->values_remaining;
  ++backend->queue_reads;
  return reinterpret_cast<IOHIDValueRef>(const_cast<void*>(CFRetain(CFSTR("mock value"))));
}
} // namespace

// Run the real dispatcher and CFRunLoop with simulated device and queue operations.
#define IOHIDDeviceOpen fake_open
#define IOHIDDeviceClose fake_close
#define IOHIDDeviceGetService fake_get_service
#define IOObjectRetain fake_retain_or_release
#define IOObjectRelease fake_retain_or_release
#define IORegistryEntryCreateCFProperty fake_registry_property
#define IOHIDDeviceScheduleWithRunLoop fake_schedule
#define IOHIDDeviceUnscheduleFromRunLoop fake_unschedule
#define IOHIDDeviceRegisterRemovalCallback fake_register_removal
#define IOHIDDeviceRegisterInputReportCallback fake_register_report
#define IOHIDDeviceCopyMatchingElements fake_copy_elements
#define IOHIDQueueCreate fake_queue_create
#define IOHIDQueueRegisterValueAvailableCallback fake_queue_register
#define IOHIDQueueScheduleWithRunLoop fake_queue_schedule
#define IOHIDQueueUnscheduleFromRunLoop fake_queue_unschedule
#define IOHIDQueueStart fake_queue_start
#define IOHIDQueueStop fake_queue_stop
#define IOHIDQueueCopyNextValueWithTimeout fake_queue_next
#define IOHIDValueGetLength fake_value_length
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>

namespace {
using monitor = pqrs::osx::iokit_hid_device_events_monitor;
using status = monitor::request_status;
using error_source = monitor::error_source;
using submission = monitor::submission_status;

static_assert(std::is_const_v<std::remove_reference_t<decltype(*std::declval<monitor::input_values>().values)>>);
static_assert(std::is_const_v<std::remove_reference_t<decltype(*std::declval<monitor::input_report>().report)>>);

void require_accepted(submission result) {
  if (result != submission::accepted) {
    throw std::runtime_error("request does not have an asynchronous completion");
  }
}

template <typename T>
T wait(std::future<T> future) {
  if (future.wait_for(5s) != std::future_status::ready) {
    throw std::runtime_error("timed out waiting for asynchronous test work");
  }
  return future.get();
}

template <typename T>
struct notification final {
  std::shared_ptr<std::promise<T>> promise{std::make_shared<std::promise<T>>()};
  std::future<T> future{promise->get_future()};

  auto callback() const {
    return [promise = promise](const T& value) {
      promise->set_value(value);
    };
  }

  T get() { return wait(std::move(future)); }
};

class fixture final {
public:
  explicit fixture(pqrs::dispatcher::dispatcher::execution_wrapper wrapper = {})
      : dispatcher(std::make_shared<pqrs::dispatcher::dispatcher>(clock, std::move(wrapper))) {
    backend = &iokit;
  }

  ~fixture() {
    run_loop->terminate();
    dispatcher->terminate();
    backend = nullptr;
  }

  auto make_monitor(monitor::parameters parameters = {.observe_input_values = false}) const {
    auto device = reinterpret_cast<IOHIDDeviceRef>(const_cast<void*>(static_cast<const void*>(CFSTR("mock device"))));
    return std::make_unique<monitor>(dispatcher, run_loop, device, parameters);
  }

  void sync_run_loop() const {
    auto done = std::make_shared<std::promise<void>>();
    run_loop->enqueue(^{ done->set_value(); });
    wait(done->get_future());
  }

  void wait_for_timer(std::chrono::milliseconds interval) const {
    auto done = std::make_shared<std::promise<void>>();
    run_loop->enqueue(^{
      const auto fire_at = CFAbsoluteTimeGetCurrent() + std::chrono::duration<double>(interval).count();
      auto timer = CFRunLoopTimerCreateWithHandler(kCFAllocatorDefault, fire_at, 0, 0, 0,
                                                   ^(CFRunLoopTimerRef) { done->set_value(); });
      CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopCommonModes);
      CFRelease(timer);
    });
    wait(done->get_future());
  }

  fake_iokit iokit;
  std::shared_ptr<pqrs::dispatcher::hardware_time_source> clock = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  std::shared_ptr<pqrs::dispatcher::dispatcher> dispatcher;
  std::shared_ptr<pqrs::cf::run_loop_thread> run_loop = std::make_shared<pqrs::cf::run_loop_thread>();
};

class dispatcher_probe final : public pqrs::dispatcher::extra::dispatcher_client {
public:
  using dispatcher_client::dispatcher_client;

  ~dispatcher_probe() override { detach_from_dispatcher(); }
};

monitor::request_result start(monitor& m, IOOptionBits options = kIOHIDOptionsTypeNone,
                              std::chrono::milliseconds interval = 0ms) {
  notification<monitor::request_result> result;
  require_accepted(m.async_start(options, interval, result.callback()));
  return result.get();
}

monitor::request_result stop(monitor& m) {
  notification<monitor::request_result> result;
  require_accepted(m.async_stop(result.callback()));
  return result.get();
}

monitor::request_result shutdown(monitor& m) {
  notification<monitor::request_result> result;
  require_accepted(m.async_shutdown(result.callback()));
  return result.get();
}
} // namespace

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "a subscription owns all its handlers and delivery continues after an exception"_test = [] {
    notification<bool> callback_error;
    fixture f([report = callback_error.callback()](const auto& work) {
      try {
        work();
      } catch (const std::runtime_error& error) {
        report(std::string_view(error.what()) == "started handler");
      }
    });
    auto m = f.make_monitor();
    auto throwing_subscription = m->connect({
        .started = [](const auto&) {
          throw std::runtime_error("started handler");
        },
    });
    size_t starts = 0;
    size_t stops = 0;
    const monitor::handlers handlers{
        .started = [&](const auto&) {
          ++starts;
        },
        .stopped = [&](const auto&) {
          ++stops;
        },
    };
    auto subscription = m->connect(handlers);
    expect(subscription.connected());
    expect(!m->connect({}).connected());

    expect(start(*m).status == status::started);
    expect(callback_error.get());
    expect(eq(starts, size_t{1}));

    subscription.reset();
    expect(stop(*m).status == status::stopped);
    throwing_subscription.reset();
    expect(start(*m).status == status::started);
    expect(eq(starts, size_t{1}));
    expect(eq(stops, size_t{0}));
  };

  "a stop submitted inside can_open supersedes the start before opening"_test = [] {
    fixture f;
    notification<monitor::request_result> stopped;
    monitor* active = nullptr;
    auto m = f.make_monitor({.observe_input_values = false,
                             .can_open = [&](IOOptionBits) {
                               require_accepted(active->async_stop(stopped.callback()));
                               return true;
                             }});
    active = m.get();

    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::superseded);
    expect(stopped.get().status == status::already_stopped);
    expect(f.iokit.opens == 0);
  };

  "a start submitted inside can_close supersedes the stop before closing"_test = [] {
    fixture f;
    notification<monitor::request_result> stopping;
    notification<monitor::request_result> restarting;
    auto m = f.make_monitor();
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);

    require_accepted(m->async_stop_when([&] {
      require_accepted(m->async_start(kIOHIDOptionsTypeSeizeDevice, 0ms, restarting.callback()));
      return true;
    },
                                        stopping.callback()));

    expect(stopping.get().status == status::superseded);
    expect(restarting.get().status == status::already_started);
    expect(f.iokit.opens == 1);
    expect(f.iokit.closes == 0);
    expect(m->seized());
  };

  "a deferred mode change keeps the existing connection open"_test = [] {
    fixture f;
    auto m = f.make_monitor({.observe_input_values = false,
                             .can_open = [](IOOptionBits options) {
                               return options == kIOHIDOptionsTypeNone;
                             }});
    auto initial = start(*m);
    auto deferred = start(*m, kIOHIDOptionsTypeSeizeDevice);

    expect(deferred.status == status::deferred);
    expect(deferred.device_connection && initial.device_connection &&
           deferred.device_connection->id == initial.device_connection->id);
    expect(f.iokit.opens == 1);
    expect(f.iokit.closes == 0);
  };

  "the guarded stop fixes its first fence and automatically reevaluates on delivery"_test = [] {
    fixture f;
    notification<monitor::request_result> stopped;
    auto first_entered = std::make_shared<std::promise<void>>();
    auto later_entered = std::make_shared<std::promise<void>>();
    std::promise<void> release_first;
    std::promise<void> release_later;
    auto first_gate = release_first.get_future();
    auto later_gate = release_later.get_future();
    auto first_check = std::make_shared<std::promise<void>>();
    auto did_check = first_check->get_future();
    std::atomic<bool> can_close{false};
    std::atomic<int> checks{0};
    auto m = f.make_monitor({.observe_input_values = false, .observe_input_reports = true});
    auto subscription = m->connect({
        .input_report_arrived = [&](const auto& input) {
          if (input.report_id == 1) {
            first_entered->set_value();
            first_gate.wait_for(5s);
          } else {
            later_entered->set_value();
            later_gate.wait_for(5s);
          }
        },
    });
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);

    f.run_loop->enqueue(^{ backend->report(1); });
    wait(first_entered->get_future());
    require_accepted(m->async_stop_when([&] {
      if (++checks == 1) {
        first_check->set_value();
      }
      return can_close.load();
    },
                                        stopped.callback()));
    f.sync_run_loop();
    expect(checks == 0);
    expect(f.iokit.closes == 0);

    f.run_loop->enqueue(^{ backend->report(2); });
    f.sync_run_loop();
    release_first.set_value();
    wait(later_entered->get_future());
    if (expect(did_check.wait_for(5s) == std::future_status::ready)) {
      expect(f.iokit.closes == 0);
      can_close = true;
      m->async_reevaluate_stop();
      f.sync_run_loop();
      expect(f.iokit.closes == 1);
    }
    release_later.set_value();
    expect(stopped.get().status == status::stopped);
  };

  "stop completion survives two competing stops with no connection"_test = [] {
    fixture f;
    notification<monitor::request_result> started;
    notification<monitor::request_result> first;
    notification<monitor::request_result> second;
    auto gate = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::future<void>>(gate->get_future());
    std::atomic<int> state_changes{0};
    auto m = f.make_monitor();
    auto subscription = m->connect({
        .started = [&](const auto&) {
          ++state_changes;
        },
        .stopped = [&](const auto&) {
          ++state_changes;
        },
    });

    f.run_loop->enqueue(^{ release->wait_for(5s); });
    require_accepted(m->async_start(kIOHIDOptionsTypeNone, 100ms, started.callback()));
    require_accepted(m->async_stop(first.callback()));
    require_accepted(m->async_stop(second.callback()));
    gate->set_value();

    expect(started.get().status == status::superseded);
    expect(first.get().status == status::superseded);
    expect(second.get().status == status::already_stopped);
    expect(state_changes == 0);
    expect(f.iokit.opens == 0);
    expect(f.iokit.closes == 0);
  };

  "an idle stop completes on the dispatcher without a state change"_test = [] {
    fixture f;
    notification<monitor::request_result> stopped;
    std::atomic<bool> signaled{false};
    std::atomic<bool> on_dispatcher{false};
    auto m = f.make_monitor();
    auto subscription = m->connect({
        .stopped = [&](const auto&) {
          signaled = true;
        },
    });
    require_accepted(m->async_stop_when([] {
      return false;
    },
                                        [&](const auto& result) {
                                          on_dispatcher = m->dispatcher_thread();
                                          stopped.callback()(result);
                                        }));

    expect(stopped.get().status == status::already_stopped);
    expect(on_dispatcher.load());
    expect(!signaled.load());
  };

  "close failure preserves the connection and resumes queue delivery until a later successful stop"_test = [] {
    fixture f;
    notification<size_t> values;
    notification<monitor::error_event> close_error;
    std::vector<monitor::stopped_event> transitions;
    auto m = f.make_monitor({.observe_input_values = true});
    auto subscription = m->connect({
        .stopped = [&](const auto& event) {
          transitions.push_back(event);
        },
        .input_values_arrived = [callback = values.callback()](const auto& event) {
          callback(event.values->size());
        },
        .error_occurred = close_error.callback(),
    });
    auto initial = start(*m, kIOHIDOptionsTypeSeizeDevice);

    f.iokit.close_result = kIOReturnError;
    f.run_loop->enqueue(^{ backend->values_remaining = 1; });
    auto failed = stop(*m);
    expect(failed.status == status::failed);
    const auto reported_error = close_error.get();
    expect(reported_error.source == error_source::close_device);
    expect(reported_error.code.get() == kIOReturnError);
    expect(failed.error && failed.error->source == reported_error.source &&
           failed.error->code == reported_error.code);
    expect(failed.device_connection && initial.device_connection &&
           failed.device_connection->id == initial.device_connection->id);
    expect(m->seized());
    expect(transitions.empty());
    expect(f.iokit.queue_starts == 2);
    expect(f.iokit.queue_unschedules == 0);
    expect(values.get() == 1_u);

    f.iokit.close_result = kIOReturnNotOpen;
    expect(stop(*m).status == status::stopped);
    if (expect(transitions.size() == 1_u)) {
      expect(initial.device_connection && transitions.front().closed.id == initial.device_connection->id);
      expect(transitions.front().reason == monitor::stop_reason::requested);
    }
    expect(!m->seized());
    expect(f.iokit.queue_unschedules == 1);
  };

  "a failed close during a mode change does not open the new mode"_test = [] {
    fixture f;
    std::atomic<int> stops{0};
    auto m = f.make_monitor();
    auto subscription = m->connect({
        .stopped = [&](const auto&) {
          ++stops;
        },
    });
    auto initial = start(*m, kIOHIDOptionsTypeSeizeDevice);

    f.iokit.close_result = kIOReturnError;
    auto failed = start(*m);
    expect(failed.status == status::failed);
    expect(failed.error && failed.error->code.get() == kIOReturnError);
    expect(failed.device_connection && initial.device_connection &&
           failed.device_connection->id == initial.device_connection->id);
    expect(m->seized());
    expect(f.iokit.opens == 1);
    expect(stops == 0);

    f.iokit.close_result = kIOReturnSuccess;
    auto reopened = start(*m);
    expect(reopened.status == status::started);
    expect(!m->seized());
    expect(f.iokit.opens == 2);
    expect(stops == 1);
  };

  "a failed queue creation never seizes or publishes started"_test = [] {
    fixture f;
    std::atomic<int> transitions{0};
    auto m = f.make_monitor({.observe_input_values = true});
    auto subscription = m->connect({
        .started = [&](const auto&) {
          ++transitions;
        },
    });
    f.iokit.fail_queue_create = true;

    auto failed = start(*m, kIOHIDOptionsTypeSeizeDevice, 100ms);
    expect(failed.status == status::failed);
    expect(failed.error && failed.error->code.get() == kIOReturnNoResources);
    expect(f.iokit.opens == 0);
    expect(transitions == 0);
    expect(!m->seized());

    f.iokit.fail_queue_create = false;
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);
    expect(f.iokit.opens == 1);
    expect(transitions == 1);
  };

  "queue drains yield to pending work and continue without another IOKit callback"_test = [] {
    fixture f;
    auto reads_on_first_turn = std::make_shared<std::promise<int>>();
    auto all_values = std::make_shared<std::promise<size_t>>();
    size_t delivered = 0;
    auto m = f.make_monitor({.observe_input_values = true});
    auto subscription = m->connect({
        .input_values_arrived = [&](const auto& input) {
          delivered += input.values->size();
          if (delivered >= 2049) {
            all_values->set_value(delivered);
          }
        },
    });
    expect(start(*m).status == status::started);

    f.run_loop->enqueue(^{
      auto run_loop = CFRunLoopGetCurrent();
      CFRunLoopPerformBlock(run_loop, kCFRunLoopCommonModes, ^{ reads_on_first_turn->set_value(backend->queue_reads); });
      backend->values_remaining = 2049;
      backend->values_callback(backend->values_context, kIOReturnSuccess, nullptr);
    });
    expect(wait(reads_on_first_turn->get_future()) == 1024);
    expect(wait(all_values->get_future()) == 2049_u);
  };

  "idle removal is delivered once and prevents a later open"_test = [] {
    fixture f;
    std::atomic<int> removals{0};
    std::atomic<int> stops{0};
    auto m = f.make_monitor();
    auto subscription = m->connect({
        .stopped = [&](const auto&) {
          ++stops;
        },
        .device_removed = [&] {
          ++removals;
        },
    });

    f.run_loop->enqueue(^{
      backend->remove();
      backend->remove();
    });
    expect(start(*m).status == status::device_removed);
    expect(stop(*m).status == status::device_removed);
    expect(removals == 1);
    expect(stops == 0);
    expect(f.iokit.opens == 0);
    expect(f.iokit.unschedules == 1);
  };

  "removal stops an opened connection and resolves its waiting stop"_test = [] {
    fixture f;
    notification<monitor::request_result> stopped;
    std::vector<monitor::stop_reason> stop_reasons;
    std::atomic<int> removals{0};
    auto m = f.make_monitor();
    auto subscription = m->connect({
        .stopped = [&](const auto& event) {
          stop_reasons.push_back(event.reason);
        },
        .device_removed = [&] {
          ++removals;
        },
    });
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);

    require_accepted(m->async_stop_when([] {
      return false;
    },
                                        stopped.callback()));
    f.run_loop->enqueue(^{ backend->remove(); });
    expect(stopped.get().status == status::device_removed);
    expect(stop_reasons == std::vector{monitor::stop_reason::device_removal});
    expect(removals == 1);
    expect(f.iokit.closes == 1);
    expect(!m->seized());
  };

  "a retrying start completes on removal and has no later retry"_test = [] {
    fixture f;
    notification<monitor::request_result> starting;
    notification<monitor::error_event> open_error;
    auto m = f.make_monitor();
    auto subscription = m->connect({
        .error_occurred = open_error.callback(),
    });
    f.iokit.open_result = kIOReturnExclusiveAccess;
    require_accepted(m->async_start(kIOHIDOptionsTypeNone, 200ms, starting.callback()));
    auto error = open_error.get();
    expect(error.source == error_source::open_device);
    expect(error.code.get() == kIOReturnExclusiveAccess);

    f.run_loop->enqueue(^{ backend->remove(); });
    expect(starting.get().status == status::device_removed);
    auto attempts = f.iokit.opens.load();
    f.wait_for_timer(250ms);
    expect(f.iokit.opens == attempts);
  };

  "a slow consumer bounds the input backlog and closes the connection"_test = [] {
    fixture f;
    auto m = f.make_monitor({.observe_input_values = false, .observe_input_reports = true});
    std::atomic<size_t> delivered{0};
    std::atomic<int> overruns{0};
    notification<monitor::stopped_event> stopped;
    auto subscription = m->connect({
        .stopped = stopped.callback(),
        .input_report_arrived = [&](const auto&) {
          ++delivered;
        },
        .error_occurred = [&](const auto& error) {
          if (error.source == error_source::input_overrun && error.code.get() == kIOReturnOverrun) {
            ++overruns;
          }
        },
    });
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);

    dispatcher_probe blocker(f.dispatcher);
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto gate = std::make_shared<std::future<void>>(release->get_future());
    blocker.enqueue_to_dispatcher([entered, gate] {
      entered->set_value();
      gate->wait_for(5s);
    });
    wait(entered->get_future());

    f.run_loop->enqueue(^{
      for (uint32_t id = 0; id < 80; ++id) {
        backend->report(id);
      }
    });
    f.sync_run_loop();
    f.sync_run_loop();
    expect(f.iokit.closes == 1);
    expect(!m->seized());
    release->set_value();

    expect(stopped.get().reason == monitor::stop_reason::input_overrun);
    expect(delivered == 64);
    expect(overruns == 1);
  };

  "report observation fails before opening when the report buffer would exceed its limit"_test = [] {
    fixture f;
    f.iokit.max_input_report_size = 8 * 1024 * 1024 + 1;
    auto m = f.make_monitor({.observe_input_values = true, .observe_input_reports = true});

    const auto result = start(*m, kIOHIDOptionsTypeSeizeDevice);
    expect(result.status == status::failed);
    expect(result.error && result.error->code.get() == kIOReturnMessageTooLarge);
    expect(f.iokit.opens == 0);
    expect(f.iokit.queue_creates == 0);
    expect(f.iokit.native_report_buffer == nullptr);
  };

  "a value batch that exceeds the retained byte budget closes the connection"_test = [] {
    fixture f;
    auto m = f.make_monitor({.observe_input_values = true});
    notification<monitor::stopped_event> stopped;
    std::atomic<int> delivered{0};
    auto subscription = m->connect({
        .stopped = stopped.callback(),
        .input_values_arrived = [&](const auto&) {
          ++delivered;
        },
    });
    expect(start(*m).status == status::started);

    f.run_loop->enqueue(^{
      backend->value_length = 3 * 1024 * 1024;
      backend->values_remaining = 3;
      backend->values_callback(backend->values_context, kIOReturnSuccess, nullptr);
    });
    expect(stopped.get().reason == monitor::stop_reason::input_overrun);
    expect(delivered == 0);
    expect(f.iokit.closes == 1);
  };

  "an observation overrun retries a transient close failure"_test = [] {
    fixture f;
    auto m = f.make_monitor({.observe_input_values = true});
    notification<monitor::stopped_event> stopped;
    auto subscription = m->connect({
        .stopped = stopped.callback(),
    });
    expect(start(*m).status == status::started);
    f.iokit.close_result = kIOReturnBusy;

    f.run_loop->enqueue(^{
      backend->on_close = [] {
        backend->close_result = kIOReturnSuccess;
      };
      backend->value_length = 3 * 1024 * 1024;
      backend->values_remaining = 3;
      backend->values_callback(backend->values_context, kIOReturnSuccess, nullptr);
    });
    f.wait_for_timer(700ms);
    expect(f.iokit.closes == 2);
    if (f.iokit.closes == 2) {
      expect(stopped.get().reason == monitor::stop_reason::input_overrun);
    }
  };

  "the same mode resumes input after three failed overrun close attempts"_test = [] {
    fixture f;
    notification<monitor::input_values> delivered;
    auto m = f.make_monitor({.observe_input_values = true});
    auto subscription = m->connect({
        .input_values_arrived = delivered.callback(),
    });
    const auto initial = start(*m);
    expect(initial.status == status::started);
    f.iokit.close_result = kIOReturnBusy;
    auto third_close = std::make_shared<std::promise<void>>();

    f.run_loop->enqueue(^{
      backend->on_close = [third_close] {
        if (backend->closes == 3) {
          third_close->set_value();
        }
      };
      backend->value_length = 3 * 1024 * 1024;
      backend->values_remaining = 3;
      backend->values_callback(backend->values_context, kIOReturnSuccess, nullptr);
    });
    wait(third_close->get_future());
    f.wait_for_timer(500ms);
    expect(f.iokit.closes == 3);
    expect(f.iokit.native_open.load());
    f.iokit.close_result = kIOReturnSuccess;

    const auto reopened = start(*m);
    expect(reopened.status == status::started);
    expect(f.iokit.opens == 2);
    expect(f.iokit.closes == 4);
    if (expect(initial.device_connection.has_value() && reopened.device_connection.has_value())) {
      expect(reopened.device_connection->id != initial.device_connection->id);
      expect(reopened.device_connection->open_options == kIOHIDOptionsTypeNone);
      f.run_loop->enqueue(^{
        backend->value_length = 1;
        backend->values_remaining = 1;
        backend->values_callback(backend->values_context, kIOReturnSuccess, nullptr);
      });
      const auto input = delivered.get();
      expect(input.source.id == reopened.device_connection->id);
      expect(input.values->size() == 1_u);
    }
  };

  "a terminated dispatcher prevents the first open and queue creation"_test = [] {
    fixture f;
    auto m = f.make_monitor({.observe_input_values = true});
    f.dispatcher->terminate();

    expect(m->async_start(kIOHIDOptionsTypeSeizeDevice, 0ms) == submission::cleanup_only);
    f.sync_run_loop();
    expect(f.iokit.opens == 0);
    expect(f.iokit.queue_creates == 0);
    expect(!m->seized());
  };

  "a terminated dispatcher prevents a queued open retry"_test = [] {
    fixture f;
    auto m = f.make_monitor();
    f.iokit.open_result = kIOReturnBusy;
    f.iokit.on_open = [&] {
      f.dispatcher->terminate();
    };

    require_accepted(m->async_start(kIOHIDOptionsTypeSeizeDevice, 10ms));
    f.wait_for_timer(50ms);
    expect(f.iokit.opens == 1);
    expect(!m->seized());
  };

  "a successful open is rolled back when the dispatcher terminates during IOKit open"_test = [] {
    fixture f;
    auto m = f.make_monitor({.observe_input_values = true});
    f.iokit.on_open = [&] {
      f.dispatcher->terminate();
    };

    require_accepted(m->async_start(kIOHIDOptionsTypeSeizeDevice, 0ms));
    f.sync_run_loop();
    expect(f.iokit.opens == 1);
    expect(f.iokit.closes == 1);
    expect(f.iokit.queue_unschedules == 1);
    expect(!f.iokit.native_open.load());
    expect(!m->seized());
  };

  "dispatcher termination releases a seized device even without subsequent input"_test = [] {
    fixture f;
    auto m = f.make_monitor();
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);
    f.dispatcher->terminate();

    f.wait_for_timer(750ms);
    expect(f.iokit.closes == 1);
    expect(!m->seized());
  };

  "a busy dispatcher does not cause a seized device to be released"_test = [] {
    fixture f;
    auto m = f.make_monitor();
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);

    dispatcher_probe probe(f.dispatcher);
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto gate = std::make_shared<std::future<void>>(release->get_future());
    probe.enqueue_to_dispatcher([entered, gate] {
      entered->set_value();
      gate->wait_for(5s);
    });
    wait(entered->get_future());

    f.wait_for_timer(350ms);
    expect(f.iokit.closes == 0);
    expect(m->seized());
    release->set_value();
  };

  "a start rejected by a terminated dispatcher releases an existing seized connection"_test = [] {
    fixture f;
    auto m = f.make_monitor();
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);
    f.dispatcher->terminate();

    expect(m->async_start(kIOHIDOptionsTypeSeizeDevice, 0ms) == submission::cleanup_only);
    f.sync_run_loop();
    f.sync_run_loop();
    expect(f.iokit.opens == 1);
    expect(f.iokit.closes == 1);
    expect(!m->seized());
  };

  "a throwing filter initializer rolls back the open before publishing a connection"_test = [] {
    fixture f;
    int initializations = 0;
    auto m = f.make_monitor({
        .observe_input_values = true,
        .observe_input_reports = true,
        .input_report_filter_started = [&] {
          if (++initializations == 1) {
            throw std::runtime_error("filter initialization failed");
          }
        },
    });
    size_t starts = 0;
    size_t stops = 0;
    notification<monitor::input_report> report;
    notification<monitor::error_event> reported_error;
    auto subscription = m->connect({
        .started = [&](const auto&) {
          ++starts;
        },
        .stopped = [&](const auto&) {
          ++stops;
        },
        .input_report_arrived = report.callback(),
        .error_occurred = reported_error.callback(),
    });

    const auto result = start(*m, kIOHIDOptionsTypeSeizeDevice);
    expect(result.status == status::failed);
    expect(!result.device_connection.has_value());
    const auto error = reported_error.get();
    expect(error.source == error_source::input_report_filter_started);
    expect(result.error && result.error->source == error.source && result.error->code == error.code);
    expect(eq(starts, size_t{0}));
    expect(eq(stops, size_t{0}));
    expect(f.iokit.closes == 1);
    expect(f.iokit.queue_unschedules == 1);
    expect(!f.iokit.native_open.load());
    expect(!m->seized());

    f.run_loop->enqueue(^{ backend->report(1); });
    f.sync_run_loop();
    expect(start(*m).status == status::started);
    f.run_loop->enqueue(^{ backend->report(2); });
    expect(eq(report.get().report_id, 2u));
    expect(eq(starts, size_t{1}));
  };

  "a failed filter rollback leaves an unpublished open available for a later close"_test = [] {
    fixture f;
    auto m = f.make_monitor({
        .observe_input_values = true,
        .observe_input_reports = true,
        .input_report_filter_started = [] {
          throw std::runtime_error("filter initialization failed");
        },
    });
    size_t starts = 0;
    size_t stops = 0;
    std::vector<monitor::error_source> errors;
    auto subscription = m->connect({
        .started = [&](const auto&) {
          ++starts;
        },
        .stopped = [&](const auto&) {
          ++stops;
        },
        .error_occurred = [&](const auto& error) {
          errors.push_back(error.source);
        },
    });

    f.iokit.close_result = kIOReturnBusy;
    const auto failed = start(*m, kIOHIDOptionsTypeSeizeDevice);
    expect(failed.status == status::failed);
    expect(!failed.device_connection.has_value());
    expect(failed.error && failed.error->source == error_source::close_device);
    expect((errors == std::vector{error_source::input_report_filter_started, error_source::close_device}));
    expect(f.iokit.native_open.load());
    expect(f.iokit.queue_unschedules == 1);
    expect(!m->seized());

    f.iokit.close_result = kIOReturnSuccess;
    const auto cleanup = stop(*m);
    expect(cleanup.status == status::stopped);
    expect(!cleanup.device_connection.has_value());
    expect(!f.iokit.native_open.load());
    expect(f.iokit.closes == 2);
    expect(f.iokit.last_close_options == kIOHIDOptionsTypeSeizeDevice);
    expect(eq(starts, size_t{0}));
    expect(eq(stops, size_t{0}));
  };

  "dispatcher termination retries closing an unpublished seized device"_test = [] {
    for (const auto open_result : {kIOReturnSuccess, kIOReturnExclusiveAccess}) {
      fixture f;
      auto m = f.make_monitor({
          .observe_input_values = false,
          .observe_input_reports = true,
          .input_report_filter_started = [] {
            throw std::runtime_error("filter initialization failed");
          },
      });
      size_t transitions = 0;
      auto subscription = m->connect({
          .started = [&](const auto&) {
            ++transitions;
          },
          .stopped = [&](const auto&) {
            ++transitions;
          },
      });
      f.iokit.open_result = open_result;
      f.iokit.close_result = kIOReturnBusy;
      f.iokit.on_close = [] {
        if (backend->closes == 2) {
          backend->close_result = kIOReturnSuccess;
        }
      };

      const auto failed = start(*m, kIOHIDOptionsTypeSeizeDevice);
      expect(failed.status == status::failed);
      expect(!failed.device_connection.has_value());
      expect(f.iokit.closes == 1);
      expect(f.iokit.native_open.load());
      expect(!m->seized());

      f.dispatcher->terminate();
      f.wait_for_timer(1250ms);
      expect(f.iokit.closes == 3);
      expect(f.iokit.last_close_options == kIOHIDOptionsTypeSeizeDevice);
      expect(!f.iokit.native_open.load());
      expect(eq(transitions, size_t{0}));
    }
  };

  "reports outlive delivery and a throwing filter emits a typed error"_test = [] {
    fixture f;
    notification<monitor::error_event> error;
    notification<monitor::input_report> first;
    notification<monitor::input_report> second;
    auto m = f.make_monitor({
        .observe_input_values = false,
        .observe_input_reports = true,
        .input_report_filter = [](auto id, auto) {
          if (id == 1) {
            throw std::runtime_error("filter failure");
          }
          return id != 2;
        },
    });
    auto subscription = m->connect({
        .input_report_arrived = [on_first = first.callback(), on_second = second.callback()](const auto& report) {
          if (report.report_id == 3) {
            on_first(report);
          } else {
            on_second(report);
          }
        },
        .error_occurred = error.callback(),
    });
    expect(start(*m).status == status::started);
    f.run_loop->enqueue(^{
      backend->report(1);
      backend->report(2);
      backend->report(3, kIOReturnSuccess, 43);
      backend->report(4, kIOReturnSuccess, 44);
    });
    const auto reported_error = error.get();
    expect(reported_error.source == error_source::input_report_filter);
    expect(reported_error.code.get() == kIOReturnError);
    const auto first_report = first.get();
    const auto second_report = second.get();
    expect(shutdown(*m).status == status::stopped);
    subscription.reset();
    m.reset();

    expect(eq(first_report.report_id, 3u));
    expect(eq(second_report.report_id, 4u));
    expect(*first_report.report == std::vector<uint8_t>{43});
    expect(*second_report.report == std::vector<uint8_t>{44});
  };

  "an undeliverable IOKit report error releases a seized connection"_test = [] {
    fixture f;
    notification<monitor::error_event> received_error;
    auto m = f.make_monitor({.observe_input_values = false, .observe_input_reports = true});
    auto subscription = m->connect({
        .error_occurred = received_error.callback(),
    });
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);

    f.run_loop->enqueue(^{ backend->report(1, kIOReturnIOError); });
    auto error = received_error.get();
    expect(error.source == error_source::input_report_callback);
    expect(error.code.get() == kIOReturnIOError);
    expect(m->seized());
    f.dispatcher->terminate();

    f.run_loop->enqueue(^{ backend->report(2, kIOReturnIOError); });
    f.sync_run_loop();
    f.sync_run_loop();
    expect(f.iokit.closes == 1);
    expect(!m->seized());
  };

  "a guarded stop releases a seized device when its dispatcher has terminated"_test = [] {
    fixture f;
    std::atomic<int> checks{0};
    auto m = f.make_monitor();
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);
    f.dispatcher->terminate();

    expect(m->async_stop_when([&] {
      ++checks;
      return false;
    }) == submission::cleanup_only);
    f.sync_run_loop();
    expect(checks == 0);
    expect(f.iokit.closes == 1);
    expect(!m->seized());
  };

  "a rejected input delivery releases a seized device on the run loop"_test = [] {
    fixture f;
    auto m = f.make_monitor({.observe_input_values = false, .observe_input_reports = true});
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);
    f.dispatcher->terminate();

    f.run_loop->enqueue(^{ backend->report(1); });
    // The report callback queues a cleanup block on the same run loop.
    f.sync_run_loop();
    f.sync_run_loop();
    expect(f.iokit.closes == 1);
    expect(!m->seized());
  };

  "dispatcher termination during a stop guard skips waiting for later input"_test = [] {
    fixture f;
    auto m = f.make_monitor();
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);

    require_accepted(m->async_stop_when([&] {
      f.dispatcher->terminate();
      return false;
    }));
    f.sync_run_loop();
    expect(f.iokit.closes == 1);
    expect(!m->seized());
  };

  "an exception from the stop guard does not prevent release after dispatcher termination"_test = [] {
    fixture f;
    auto m = f.make_monitor();
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);

    require_accepted(m->async_stop_when([&]() -> bool {
      f.dispatcher->terminate();
      throw std::runtime_error("stop guard lost its dispatcher");
    }));
    f.sync_run_loop();
    f.sync_run_loop();
    expect(f.iokit.closes == 1);
    expect(!m->seized());
  };

  "automatic release retries a transient close failure without further input"_test = [] {
    fixture f;
    auto m = f.make_monitor();
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);
    f.iokit.close_result = kIOReturnBusy;
    f.run_loop->enqueue(^{ backend->on_close = [] {
                             backend->close_result = kIOReturnSuccess;
                           }; });
    f.sync_run_loop();
    f.dispatcher->terminate();

    f.wait_for_timer(750ms);
    expect(f.iokit.closes == 2);
    expect(!f.iokit.native_open.load());
    expect(!m->seized());
  };

  "automatic release stops retrying after repeated close failures"_test = [] {
    fixture f;
    auto m = f.make_monitor({.observe_input_values = false, .observe_input_reports = true});
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);
    f.iokit.close_result = kIOReturnError;
    f.dispatcher->terminate();

    f.run_loop->enqueue(^{
      for (uint32_t id = 1; id <= 10; ++id) {
        backend->report(id);
      }
    });
    f.wait_for_timer(1250ms);
    expect(f.iokit.closes == 3);
    expect(m->seized());

    f.iokit.close_result = kIOReturnSuccess;
    expect(m->async_stop() == submission::cleanup_only);
    f.sync_run_loop();
    expect(f.iokit.closes == 4);
    expect(!m->seized());
  };

  "device removal cancels pending automatic release retries"_test = [] {
    fixture f;
    auto m = f.make_monitor({.observe_input_values = false, .observe_input_reports = true});
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);
    f.iokit.close_result = kIOReturnError;
    auto first_close = std::make_shared<std::promise<void>>();
    f.run_loop->enqueue(^{
      backend->on_close = [first_close] {
        if (backend->closes == 1) {
          first_close->set_value();
        }
      };
    });
    f.sync_run_loop();
    f.dispatcher->terminate();
    f.run_loop->enqueue(^{ backend->report(1); });
    wait(first_close->get_future());

    f.run_loop->enqueue(^{ backend->remove(); });
    f.sync_run_loop();
    expect(!m->seized());
    const auto attempts = f.iokit.closes.load();
    f.wait_for_timer(650ms);
    expect(f.iokit.closes == attempts);
  };

  "exclusive access closes the native connection without lifecycle signals"_test = [] {
    fixture f;
    std::atomic<int> transitions{0};
    auto m = f.make_monitor();
    auto subscription = m->connect({
        .started = [&](const auto&) {
          ++transitions;
        },
        .stopped = [&](const auto&) {
          ++transitions;
        },
    });
    f.iokit.open_result = kIOReturnExclusiveAccess;

    auto result = start(*m, kIOHIDOptionsTypeSeizeDevice);
    expect(result.status == status::failed);
    expect(result.error && result.error->code.get() == kIOReturnExclusiveAccess);
    expect(f.iokit.closes == 1);
    expect(f.iokit.last_close_options == kIOHIDOptionsTypeSeizeDevice);
    expect(!f.iokit.native_open.load());
    expect(stop(*m).status == status::already_stopped);
    expect(transitions == 0);
  };

  "stop retries closing an unpublished connection after an IOKit close error"_test = [] {
    fixture f;
    std::atomic<int> stops{0};
    auto m = f.make_monitor();
    auto subscription = m->connect({
        .stopped = [&](const auto&) {
          ++stops;
        },
    });
    f.iokit.open_result = kIOReturnExclusiveAccess;
    f.iokit.close_result = kIOReturnError;

    auto result = start(*m);
    expect(result.status == status::failed);
    expect(result.error && result.error->code.get() == kIOReturnError);
    expect(f.iokit.native_open.load());
    expect(f.iokit.closes == 1);

    f.iokit.close_result = kIOReturnSuccess;
    auto stopped = stop(*m);
    expect(stopped.status == status::stopped);
    expect(!stopped.device_connection.has_value());
    expect(!f.iokit.native_open.load());
    expect(f.iokit.closes == 2);
    expect(stops == 0);
  };

  "a transient open failure is retried and resolves the same request"_test = [] {
    fixture f;
    notification<monitor::request_result> starting;
    std::atomic<int> errors{0};
    auto m = f.make_monitor();
    auto subscription = m->connect({
        .error_occurred = [&](const auto&) {
          ++errors;
          f.iokit.open_result = kIOReturnSuccess;
        },
    });
    f.iokit.open_result = kIOReturnExclusiveAccess;
    require_accepted(m->async_start(kIOHIDOptionsTypeNone, 20ms, starting.callback()));
    expect(starting.get().status == status::started);
    expect(errors == 1);
    expect(f.iokit.opens >= 2);
    expect(f.iokit.closes == f.iokit.opens - 1);
    expect(f.iokit.native_open.load());
  };

  "single-attempt and permanent open failures finish with an IOKit error"_test = [] {
    fixture f;
    auto m = f.make_monitor();
    f.iokit.open_result = kIOReturnExclusiveAccess;
    auto failure = start(*m);
    expect(failure.status == status::failed);
    expect(failure.error && failure.error->code.get() == kIOReturnExclusiveAccess);
    expect(f.iokit.opens == 1);

    f.iokit.open_result = kIOReturnNotPermitted;
    auto permanent = start(*m, kIOHIDOptionsTypeNone, 10ms);
    expect(permanent.status == status::failed);
    expect(permanent.error && permanent.error->code.get() == kIOReturnNotPermitted);
    expect(f.iokit.opens == 2);
  };

  "an IOKit device-gone result ends the monitor without a removal callback"_test = [] {
    fixture f;
    std::atomic<int> removals{0};
    auto m = f.make_monitor();
    auto subscription = m->connect({
        .device_removed = [&] {
          ++removals;
        },
    });
    expect(start(*m).status == status::started);
    f.iokit.close_result = kIOReturnNoDevice;
    expect(stop(*m).status == status::device_removed);
    expect(start(*m).status == status::device_removed);
    expect(removals == 1);
    expect(f.iokit.opens == 1);
    expect(!m->seized());
  };

  "started stopped and input events retain the connection that produced them"_test = [] {
    fixture f;
    auto unblock = std::make_shared<std::promise<void>>();
    auto gate = std::make_shared<std::future<void>>(unblock->get_future());
    auto entered = std::make_shared<std::promise<void>>();
    dispatcher_probe block_dispatcher(f.dispatcher);
    notification<monitor::request_result> stopped;
    std::vector<monitor::connection> starts;
    std::vector<monitor::stopped_event> stops;
    std::vector<monitor::connection> reports;
    auto m = f.make_monitor({.observe_input_values = false, .observe_input_reports = true});
    auto subscription = m->connect({
        .started = [&](const auto& event) {
          starts.push_back(event.opened);
        },
        .stopped = [&](const auto& event) {
          stops.push_back(event);
        },
        .input_report_arrived = [&](const auto& event) {
          reports.push_back(event.source);
        },
    });

    block_dispatcher.enqueue_to_dispatcher([gate, entered] {
      entered->set_value();
      gate->wait_for(5s);
    });
    wait(entered->get_future());
    require_accepted(m->async_start(kIOHIDOptionsTypeSeizeDevice, 0ms));
    f.run_loop->enqueue(^{ backend->report(1); });
    f.sync_run_loop();
    require_accepted(m->async_start(kIOHIDOptionsTypeNone, 0ms));
    f.run_loop->enqueue(^{ backend->report(2); });
    f.sync_run_loop();
    require_accepted(m->async_stop(stopped.callback()));
    f.sync_run_loop();
    expect(!m->seized());

    unblock->set_value();
    expect(stopped.get().status == status::stopped);
    if (expect(starts.size() == 2_u && stops.size() == 2_u && reports.size() == 2_u)) {
      expect(starts[0].id != starts[1].id);
      expect(starts[0].seized());
      expect(!starts[1].seized());
      expect(reports[0].id == starts[0].id && reports[1].id == starts[1].id);
      expect(stops[0].closed.id == starts[0].id && stops[1].closed.id == starts[1].id);
      expect(stops[0].reason == monitor::stop_reason::reopen);
      expect(stops[1].reason == monitor::stop_reason::requested);
    }
  };

  "construction on the dispatcher does not wait for the device run loop"_test = [] {
    fixture f;
    auto run_loop_entered = std::make_shared<std::promise<void>>();
    auto release_run_loop = std::make_shared<std::promise<void>>();
    auto run_loop_gate = std::make_shared<std::future<void>>(release_run_loop->get_future());
    auto constructed = std::make_shared<std::promise<void>>();
    auto did_construct = constructed->get_future();
    dispatcher_probe probe(f.dispatcher);
    f.run_loop->enqueue(^{
      run_loop_entered->set_value();
      run_loop_gate->wait_for(5s);
    });
    wait(run_loop_entered->get_future());
    probe.enqueue_to_dispatcher([&f, constructed] {
      auto m = f.make_monitor();
      constructed->set_value();
    });
    expect(did_construct.wait_for(2s) == std::future_status::ready);
    release_run_loop->set_value();
  };

  "destruction on the device run loop does not wait for an in-flight notification"_test = [] {
    fixture f;
    auto destroy_on_run_loop = std::make_shared<std::promise<void>>();
    auto destroy_gate = std::make_shared<std::future<void>>(destroy_on_run_loop->get_future());
    auto destroyed = std::make_shared<std::promise<void>>();
    auto destroy_done = std::make_shared<std::shared_future<void>>(destroyed->get_future().share());
    auto callback_finished = std::make_shared<std::promise<bool>>();
    auto owner = std::make_shared<std::unique_ptr<monitor>>(f.make_monitor());

    auto subscription = (*owner)->connect({
        .started = [destroy_on_run_loop, destroy_done, callback_finished](const auto&) {
          destroy_on_run_loop->set_value();
          callback_finished->set_value(destroy_done->wait_for(2s) == std::future_status::ready);
        },
    });
    require_accepted((*owner)->async_start(kIOHIDOptionsTypeNone, 0ms));
    // The dispatcher callback can only finish after this run-loop block
    // releases the monitor whose started callback is still in flight.
    f.run_loop->enqueue(^{
      destroy_gate->wait_for(5s);
      owner->reset();
      destroyed->set_value();
    });
    expect(wait(callback_finished->get_future()));
    f.sync_run_loop();
    expect(f.iokit.closes == 1);
  };

  "destruction on the run loop cancels queued operations and notifications"_test = [] {
    fixture f;
    auto completion_called = std::make_shared<std::atomic<bool>>(false);
    const auto* context = &f;
    f.run_loop->enqueue(^{
      auto m = context->make_monitor();
      require_accepted(m->async_start(kIOHIDOptionsTypeNone, 100ms));
      require_accepted(m->async_stop([completion_called](const auto&) {
        *completion_called = true;
      }));
    });
    f.sync_run_loop();
    expect(f.iokit.opens == 0);
    expect(f.iokit.closes == 0);
    expect(!completion_called->load());
  };

  "destroying a monitor unregisters callbacks and retires its report buffer before device reuse"_test = [] {
    fixture f;
    auto m = f.make_monitor({.observe_input_values = false, .observe_input_reports = true});
    expect(start(*m).status == status::started);
    auto initial_buffer = f.iokit.native_report_buffer;
    expect(initial_buffer != nullptr);
    expect(f.iokit.native_report_length > 0);
    m.reset();
    f.sync_run_loop();

    expect(f.iokit.removal_callback == nullptr);
    expect(f.iokit.report_callback == nullptr);
    expect(f.iokit.native_report_buffer != initial_buffer);
    expect(f.iokit.native_report_length == 0);

    auto replacement = f.make_monitor();
    expect(start(*replacement).status == status::started);
    expect(f.iokit.opens == 2);
    expect(f.iokit.report_callback == nullptr);
    expect(f.iokit.native_report_length == 0);
  };

  "a canceled completion releases its captures on the dispatcher"_test = [] {
    fixture f;
    dispatcher_probe blocker(f.dispatcher);
    auto entered = std::make_shared<std::promise<void>>();
    auto unblocked = std::make_shared<std::promise<void>>();
    auto gate = std::make_shared<std::future<void>>(unblocked->get_future());
    blocker.enqueue_to_dispatcher([entered, gate] {
      entered->set_value();
      gate->wait_for(5s);
    });
    wait(entered->get_future());

    auto completed = std::make_shared<std::atomic<bool>>(false);
    auto released_on_dispatcher = std::make_shared<std::atomic<bool>>(false);
    std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher = f.dispatcher;
    auto capture = std::shared_ptr<void>(nullptr, [dispatcher, released_on_dispatcher](void*) {
      if (auto d = dispatcher.lock()) {
        *released_on_dispatcher = d->dispatcher_thread();
      }
    });
    auto m = f.make_monitor();
    require_accepted(m->async_stop([capture = std::move(capture), completed](const auto&) {
      *completed = true;
    }));
    f.sync_run_loop();
    m.reset();
    f.sync_run_loop();
    expect(!completed->load());

    auto drained = std::make_shared<std::promise<void>>();
    blocker.enqueue_to_dispatcher([drained] {
      drained->set_value();
    });
    unblocked->set_value();
    wait(drained->get_future());
    expect(released_on_dispatcher->load());
    expect(!completed->load());
  };

  "a queued shutdown rejects reopen and overlapping shutdowns complete"_test = [] {
    fixture f;
    auto m = f.make_monitor();
    expect(start(*m, kIOHIDOptionsTypeSeizeDevice).status == status::started);

    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto gate = std::make_shared<std::future<void>>(release->get_future());
    f.run_loop->enqueue(^{
      entered->set_value();
      gate->wait_for(5s);
    });
    wait(entered->get_future());

    notification<monitor::request_result> first;
    notification<monitor::request_result> second;
    notification<monitor::request_result> rejected;
    const auto shutdown_result = m->async_shutdown(first.callback());
    const auto start_result = m->async_start(kIOHIDOptionsTypeNone, 0ms, rejected.callback());
    const auto stop_result = m->async_stop();
    const auto second_shutdown_result = m->async_shutdown(second.callback());
    release->set_value();

    require_accepted(shutdown_result);
    require_accepted(second_shutdown_result);
    expect(start_result == submission::shutdown);
    expect(stop_result == submission::shutdown);
    expect(first.get().status == status::stopped);
    expect(second.get().status == status::shutdown);
    expect(rejected.future.wait_for(0ms) == std::future_status::timeout);
    expect(f.iokit.opens == 1);
    expect(f.iokit.closes == 1);
    expect(f.iokit.unschedules == 1);
  };

  "shutdown without a dispatcher reports cleanup only and unregisters the device"_test = [] {
    fixture f;
    auto m = f.make_monitor();
    expect(start(*m).status == status::started);
    f.dispatcher->terminate();

    notification<monitor::request_result> shutdown_result;
    expect(m->async_shutdown(shutdown_result.callback()) == submission::cleanup_only);
    expect(m->async_start(kIOHIDOptionsTypeNone, 0ms) == submission::shutdown);
    f.sync_run_loop();

    expect(shutdown_result.future.wait_for(0ms) == std::future_status::timeout);
    expect(f.iokit.closes == 1);
    expect(f.iokit.unschedules == 1);
    expect(!f.iokit.native_open.load());
  };

  "explicit shutdown unregisters the connection before completion"_test = [] {
    fixture f;
    notification<monitor::stopped_event> stopped;
    auto m = f.make_monitor({.observe_input_values = false, .observe_input_reports = true});
    auto subscription = m->connect({
        .stopped = stopped.callback(),
    });
    expect(start(*m).status == status::started);
    f.iokit.close_result = kIOReturnError;
    expect(shutdown(*m).status == status::failed);
    expect(f.iokit.unschedules == 0);
    expect(m->async_start(kIOHIDOptionsTypeNone, 0ms) == submission::shutdown);
    f.iokit.close_result = kIOReturnSuccess;
    expect(shutdown(*m).status == status::stopped);
    expect(stopped.get().reason == monitor::stop_reason::shutdown);
    expect(f.iokit.unschedules == 1);
    expect(m->async_start(kIOHIDOptionsTypeNone, 0ms) == submission::shutdown);
  };
}
