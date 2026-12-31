#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#include "completion_wait.hpp"
#include "dispatcher_submission.hpp"
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDQueue.h>
#include <IOKit/hid/IOHIDValue.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <atomic>
#include <boost/ut.hpp>
#include <csignal>
#include <functional>
#include <future>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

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
  std::atomic<int> access_checks{0};
  std::atomic<IOHIDAccessType> input_monitoring_access{kIOHIDAccessTypeGranted};
  std::atomic<IOHIDRequestType> last_access_request{kIOHIDRequestTypePostEvent};
  std::atomic<IOReturn> open_result{kIOReturnSuccess};
  std::atomic<IOReturn> close_result{kIOReturnSuccess};
  std::atomic<bool> native_open{false};
  std::atomic<IOOptionBits> last_close_options{kIOHIDOptionsTypeNone};
  std::function<void()> on_open;
  std::function<void()> on_close;
  std::function<void()> on_queue_read;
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
      removal_callback(removal_context,
                       kIOReturnSuccess,
                       nullptr);
    }
  }

  void report(uint32_t id, IOReturn result = kIOReturnSuccess, uint8_t byte = 42) const {
    if (report_callback) {
      report_callback(report_context,
                      result,
                      nullptr,
                      kIOHIDReportTypeInput,
                      id,
                      &byte,
                      1);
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
  if (CFEqual(key,
              CFSTR(kIOHIDMaxInputReportSizeKey))) {
    return CFNumberCreate(kCFAllocatorDefault,
                          kCFNumberSInt64Type,
                          &backend->max_input_report_size);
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

IOHIDAccessType fake_check_access(IOHIDRequestType request) {
  ++backend->access_checks;
  backend->last_access_request = request;
  return backend->input_monitoring_access;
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
  if (backend->on_queue_read) {
    backend->on_queue_read();
  }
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
#define IOHIDCheckAccess fake_check_access
#define IOHIDQueueRegisterValueAvailableCallback fake_queue_register
#define IOHIDQueueScheduleWithRunLoop fake_queue_schedule
#define IOHIDQueueUnscheduleFromRunLoop fake_queue_unschedule
#define IOHIDQueueStart fake_queue_start
#define IOHIDQueueStop fake_queue_stop
#define IOHIDQueueCopyNextValueWithTimeout fake_queue_next
#define IOHIDValueGetLength fake_value_length
#define enqueue_to_dispatcher(...) ::hid_monitor_test::submit_to_dispatcher(*this, \
                                                                            __VA_ARGS__)
#define make_thread_wait make_hid_monitor_test_thread_wait
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>
#undef make_thread_wait
#undef enqueue_to_dispatcher

namespace {
using monitor = pqrs::osx::iokit_hid_device_events_monitor;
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

template <typename T, typename Error>
void expect_make_error(std::expected<T, Error> result, Error error) {
  boost::ut::expect(!result);
  if (!result) {
    boost::ut::expect(result.error() == error);
  }
}

class fixture final {
public:
  explicit fixture(pqrs::dispatcher::dispatcher::execution_wrapper wrapper = {})
      : dispatcher(std::make_shared<pqrs::dispatcher::dispatcher>(clock,
                                                                  std::move(wrapper))) {
    monitor::initialize_shared_run_loop_thread(pqrs::cf::run_loop_thread::failure_policy::abort);
    {
      auto lease = pqrs::osx::detail::iokit_hid_device_events_monitor_shared_run_loop_thread::instance().acquire();
      run_loop = lease.thread();
    }
    backend = &iokit;
  }

  ~fixture() {
    if (run_loop) {
      terminate_run_loop();
    }
    dispatcher->terminate();
    backend = nullptr;
  }

  void terminate_run_loop() {
    monitor::terminate_shared_run_loop_thread();
    run_loop.reset();
  }

  auto make_monitor_result(monitor::parameters parameters = {.open_retry_interval = 0ms,
                                                             .observe_input_values = false},
                           monitor::handlers callbacks = {}) const {
    auto device = reinterpret_cast<IOHIDDeviceRef>(const_cast<void*>(static_cast<const void*>(CFSTR("mock device"))));
    return monitor::make({
        .dispatcher = dispatcher,
        .device = device,
        .options = std::move(parameters),
        .handlers = std::move(callbacks),
    });
  }

  auto make_monitor(monitor::parameters parameters = {.open_retry_interval = 0ms,
                                                      .observe_input_values = false},
                    monitor::handlers callbacks = {}) const {
    return make_monitor_result(std::move(parameters),
                               std::move(callbacks))
        .value();
  }

  void sync_run_loop() const {
    auto done = std::make_shared<std::promise<void>>();
    run_loop->enqueue(^{
      done->set_value();
    });
    wait(done->get_future());
  }

  void wait_for_timer(std::chrono::milliseconds interval) const {
    auto done = std::make_shared<std::promise<void>>();
    run_loop->enqueue(^{
      const auto fire_at = CFAbsoluteTimeGetCurrent() + std::chrono::duration<double>(interval).count();
      auto timer = CFRunLoopTimerCreateWithHandler(kCFAllocatorDefault,
                                                   fire_at,
                                                   0,
                                                   0,
                                                   0,
                                                   ^(CFRunLoopTimerRef) {
                                                     done->set_value();
                                                   });
      CFRunLoopAddTimer(CFRunLoopGetCurrent(),
                        timer,
                        kCFRunLoopCommonModes);
      CFRelease(timer);
    });
    wait(done->get_future());
  }

  void sync_dispatcher() const {
    dispatcher_probe_sync([&](auto& probe) {
      auto done = std::make_shared<std::promise<void>>();
      probe.enqueue_to_dispatcher([done] {
        done->set_value();
      });
      wait(done->get_future());
    });
  }

  template <typename F>
  void dispatcher_probe_sync(F function) const {
    struct probe final : pqrs::dispatcher::dispatcher_client {
      explicit probe(std::weak_ptr<pqrs::dispatcher::dispatcher> d)
          : dispatcher_client(d) {}
      ~probe() override { detach_from_dispatcher(); }
    } p(dispatcher);
    function(p);
  }

  fake_iokit iokit;
  std::shared_ptr<pqrs::dispatcher::hardware_time_source> clock = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  std::shared_ptr<pqrs::dispatcher::dispatcher> dispatcher;
  std::shared_ptr<pqrs::cf::run_loop_thread> run_loop;
};

class dispatcher_probe final : public pqrs::dispatcher::dispatcher_client {
public:
  explicit dispatcher_probe(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher)
      : dispatcher_client(std::move(dispatcher)) {}

  ~dispatcher_probe() override { detach_from_dispatcher(); }
};

struct captured_resource final {
  int* owner;
  std::atomic<bool>* destroyed;

  ~captured_resource() {
    ++*owner;
    *destroyed = true;
  }
};

} // namespace

int main(int argc, char** argv) {
  if (argc == 2) {
    fixture f;
    std::unique_ptr<monitor> m;
    std::promise<void> done;
    auto completed = done.get_future();
    if (std::string_view(argv[1]) == "--native-destruction") {
      m = f.make_monitor();
      f.sync_run_loop();
      auto pointer = m.release();
      auto completion = &done;
      f.run_loop->enqueue(^{
        delete pointer;
        completion->set_value();
      });
    } else {
      f.dispatcher_probe_sync([&](auto& probe) {
        auto created = std::make_shared<std::promise<void>>();
        probe.enqueue_to_dispatcher([&, created] {
          if (std::string_view(argv[1]) == "--initial-destruction") {
            m = f.make_monitor({.observe_input_values = false}, {.started = [&](const auto&) {
                                 m.reset();
                                 done.set_value();
                               }});
          } else {
            m = f.make_monitor({.observe_input_values = false,
                                .observe_input_reports = true},
                               {.input_report_arrived = [&](const auto&) {
                                 m.reset();
                                 done.set_value();
                               }});
          }
          created->set_value();
        });
        wait(created->get_future());
      });
      if (std::string_view(argv[1]) != "--initial-destruction") {
        f.sync_run_loop();
        f.run_loop->enqueue(^{
          backend->report(1);
        });
      }
    }
    // A hang must fail the subprocess test rather than look like the expected abort.
    if (completed.wait_for(5s) != std::future_status::ready) {
      std::_Exit(2);
    }
    return 1;
  }
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "make rejects an uninitialized or stopped shared run loop"_test = [] {
    auto clock = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(clock);
    auto device = reinterpret_cast<IOHIDDeviceRef>(const_cast<void*>(static_cast<const void*>(CFSTR("mock device"))));
    expect_make_error(monitor::make({
                          .dispatcher = dispatcher,
                          .device = device,
                      }),
                      monitor::make_error::shared_run_loop_unavailable);
    dispatcher->terminate();
    fixture f;
    f.terminate_run_loop();
    expect_make_error(f.make_monitor_result(),
                      monitor::make_error::shared_run_loop_unavailable);
    expect(f.iokit.opens == 0);
  };

  "make rejects a null device and an expired dispatcher without native setup"_test = [] {
    fixture f;
    auto device = reinterpret_cast<IOHIDDeviceRef>(const_cast<void*>(static_cast<const void*>(CFSTR("mock device"))));
    expect_make_error(monitor::make({.dispatcher = f.dispatcher}),
                      monitor::make_error::invalid_device);
    expect_make_error(monitor::make({.device = device}),
                      monitor::make_error::dispatcher_unavailable);
    expect(f.iokit.opens == 0);
    expect(f.iokit.schedules == 0);
  };

  "make moves native filters without copying and releases captures on destruction"_test = [] {
    struct throwing_filter {
      throwing_filter() = default;
      throwing_filter(const throwing_filter&) { throw std::runtime_error("filter copy failed"); }
      throwing_filter(throwing_filter&&) = default;
      bool operator()(uint32_t, std::span<const uint8_t>) const { return true; }
    };
    fixture f;
    monitor::parameters options;
    options.input_report_filter = throwing_filter{};
    auto capture = std::make_shared<int>(42);
    std::weak_ptr<int> weak = capture;
    auto device = reinterpret_cast<IOHIDDeviceRef>(const_cast<void*>(static_cast<const void*>(CFSTR("mock device"))));
    auto result = monitor::make({
        .dispatcher = f.dispatcher,
        .device = device,
        .options = std::move(options),
        .handlers = {.started = [capture = std::move(capture)](const auto&) {}},
    });
    expect(result.has_value()) << fatal;
    expect(!weak.expired());
    f.sync_run_loop();
    expect(f.iokit.opens == 1);
    expect(f.iokit.schedules == 1);
    result->reset();
    expect(weak.expired());
    expect(f.iokit.closes == 1);
    expect(f.iokit.unschedules == 1);
    auto m = f.make_monitor();
    expect(static_cast<bool>(m));
    f.sync_run_loop();
    expect(f.iokit.opens == 2);
  };

  "destruction releases all captures even before the native cleanup block returns"_test = [] {
    for (const bool on_dispatcher : {false,
                                     true}) {
      fixture f;
      auto owner = std::make_unique<int>(0);
      std::atomic<bool> initial_destroyed{false};
      std::atomic<bool> native_destroyed{false};
      std::atomic<bool> error_capture_destroyed{false};
      auto initial = std::make_shared<captured_resource>(owner.get(),
                                                         &initial_destroyed);
      auto native = std::make_shared<captured_resource>(owner.get(),
                                                        &native_destroyed);
      auto error_capture = std::make_shared<captured_resource>(owner.get(),
                                                               &error_capture_destroyed);
      auto m = f.make_monitor({.observe_input_values = false,
                               .can_open = [native](auto) {
                                 return true;
                               }},
                              {.started = [initial](const auto&) {},
                               .error_occurred = [error_capture](const auto&) {}});
      initial.reset();
      native.reset();
      error_capture.reset();
      f.sync_run_loop();
      f.sync_dispatcher();

      {
        hid_monitor_test::completion_pause pause;
        if (on_dispatcher) {
          f.dispatcher_probe_sync([&](auto& probe) {
            auto done = std::make_shared<std::promise<void>>();
            probe.enqueue_to_dispatcher([&m, done] {
              m.reset();
              done->set_value();
            });
            wait(done->get_future());
          });
        } else {
          m.reset();
        }
        expect(initial_destroyed.load());
        expect(native_destroyed.load());
        expect(error_capture_destroyed.load());
        expect(*owner == 3);
        // The captured resources' destructors borrow owner. A delayed release
        // after this point reproduces the original use-after-free under ASan.
        owner.reset();
      }
      f.sync_run_loop();
    }
  };

  "handler exceptions propagate to the dispatcher"_test = [] {
    std::vector<std::string> reported;
    fixture f([&](const auto& work) {
      try {
        work();
      } catch (const std::runtime_error& error) {
        reported.emplace_back(error.what());
      }
    });
    std::vector<int> calls;
    std::unique_ptr<monitor> m;
    f.dispatcher_probe_sync([&](auto& probe) {
      auto done = std::make_shared<std::promise<void>>();
      probe.enqueue_to_dispatcher([&m, &calls, &f, done] {
        m = f.make_monitor({}, {.started = [&](const auto&) {
                             calls.push_back(1);
                             throw std::runtime_error("first handler failed");
                           }});
        done->set_value();
      });
      wait(done->get_future());
    });
    f.sync_run_loop();
    f.sync_dispatcher();
    expect(calls == std::vector<int>{1});
    expect(reported == std::vector<std::string>{"first handler failed"});
    m.reset();
  };

  "construction starts observation and destruction completes native cleanup"_test = [] {
    fixture f;
    notification<monitor::started_event> started;
    auto m = f.make_monitor({.open_options = kIOHIDOptionsTypeSeizeDevice,
                             .observe_input_reports = true},
                            {.started = started.callback()});
    expect(started.get().opened.seized());
    expect(m->seized());
    expect(f.iokit.native_open.load());
    m.reset();
    expect(!f.iokit.native_open.load());
    expect(f.iokit.closes == 1);
    expect(f.iokit.unschedules == 1);
    expect(f.iokit.queue_unschedules == 1);
    expect(f.iokit.removal_callback == nullptr);
    expect(f.iokit.report_callback == nullptr);
    expect(f.iokit.native_report_length == 0);
    f.terminate_run_loop();
  };

  "destruction releases the native device reference before returning"_test = [] {
    fixture f;
    auto device = pqrs::cf::adopt_cf_ptr(CFStringCreateMutable(kCFAllocatorDefault,
                                                               0));
    CFStringAppendCString(*device,
                          "owned mock device",
                          kCFStringEncodingUTF8);
    auto m = monitor::make({
                               .dispatcher = f.dispatcher,
                               .device = reinterpret_cast<IOHIDDeviceRef>(*device),
                               .options = monitor::parameters{.observe_input_values = false},
                           })
                 .value();
    f.sync_run_loop();
    m.reset();
    expect(CFGetRetainCount(*device) == 1);
  };

  "destroying immediately cancels an open queued behind native work"_test = [] {
    fixture f;
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto released = release->get_future().share();
    f.run_loop->enqueue(^{
      entered->set_value();
      released.wait();
    });
    wait(entered->get_future());
    auto m = f.make_monitor();
    auto deleting = std::async(std::launch::async, [&] {
      m.reset();
    });
    expect(deleting.wait_for(30ms) == std::future_status::timeout);
    release->set_value();
    wait(std::move(deleting));
    expect(f.iokit.closes <= 1);
    expect(!f.iokit.native_open.load());
    expect(f.iokit.schedules == f.iokit.unschedules);
  };

  "dispatcher destruction waits for native close without waiting for input delivery"_test = [] {
    fixture f;
    notification<monitor::started_event> started;
    std::atomic<int> reports{0};
    auto m = f.make_monitor({.open_options = kIOHIDOptionsTypeSeizeDevice,
                             .observe_input_reports = true},
                            {.started = started.callback(),
                             .input_report_arrived = [&](const auto&) {
                               ++reports;
                             }});
    started.get();
    auto done = std::make_shared<std::promise<void>>();
    f.dispatcher_probe_sync([&](auto& probe) {
      probe.enqueue_to_dispatcher([&f, &m, done] {
        f.run_loop->enqueue(^{
          backend->report(1);
        });
        f.sync_run_loop();
        m.reset();
        done->set_value();
      });
      wait(done->get_future());
    });
    expect(!f.iokit.native_open.load());
    expect(reports == 0);
  };

  "destruction waits for an in-flight native filter"_test = [] {
    fixture f;
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto released = release->get_future().share();
    auto m = f.make_monitor({.observe_input_values = false,
                             .observe_input_reports = true,
                             .input_report_filter = [=](auto,
                                                        auto) {
                               entered->set_value();
                               released.wait();
                               return true;
                             }});
    f.sync_run_loop();
    f.run_loop->enqueue(^{
      backend->report(1);
    });
    wait(entered->get_future());
    auto deleting = std::async(std::launch::async, [&] {
      m.reset();
    });
    expect(deleting.wait_for(30ms) == std::future_status::timeout);
    release->set_value();
    wait(std::move(deleting));
    expect(f.iokit.closes == 1);
    expect(f.iokit.report_callback == nullptr);
  };

  "device reuse closes the old mode before opening the new mode"_test = [] {
    fixture f;
    auto first = f.make_monitor({.open_options = kIOHIDOptionsTypeSeizeDevice,
                                 .observe_input_values = false});
    f.sync_run_loop();
    first.reset();
    expect(f.iokit.last_close_options == kIOHIDOptionsTypeSeizeDevice);
    f.iokit.on_open = [&] {
      expect(f.iokit.closes == 1);
    };
    auto second = f.make_monitor();
    f.sync_run_loop();
    expect(f.iokit.opens == 2);
    expect(!second->seized());
  };

  "can_open defers until a later retry"_test = [] {
    fixture f;
    std::atomic<bool> allowed{false};
    notification<monitor::started_event> started;
    auto m = f.make_monitor({.open_retry_interval = 10ms,
                             .observe_input_values = false,
                             .can_open = [&](auto) {
                               return allowed.load();
                             }},
                            {.started = started.callback()});
    f.sync_run_loop();
    expect(f.iokit.opens == 0);
    allowed = true;
    started.get();
    expect(f.iokit.opens == 1);
  };

  "destroying a deferred monitor cancels all retry work"_test = [] {
    fixture f;
    auto m = f.make_monitor({.open_retry_interval = 10ms,
                             .observe_input_values = false,
                             .can_open = [](auto) {
                               return false;
                             }});
    f.sync_run_loop();
    m.reset();
    f.wait_for_timer(30ms);
    expect(f.iokit.opens == 0);
    expect(f.iokit.unschedules == 1);
  };

  "transient open errors retry and permanent errors stop"_test = [] {
    fixture f;
    f.iokit.open_result = kIOReturnBusy;
    notification<monitor::started_event> started;
    notification<monitor::error_event> error;
    auto m = f.make_monitor({.open_retry_interval = 10ms,
                             .observe_input_values = false},
                            {.started = started.callback(),
                             .error_occurred = error.callback()});
    expect(error.get().code.get() == kIOReturnBusy);
    f.iokit.open_result = kIOReturnSuccess;
    started.get();
    expect(f.iokit.opens >= 2);
    m.reset();
    f.iokit.open_result = kIOReturnNotPermitted;
    notification<monitor::error_event> permanent;
    m = f.make_monitor({.open_retry_interval = 10ms,
                        .observe_input_values = false},
                       {.error_occurred = permanent.callback()});
    const auto permanent_error = permanent.get();
    expect(permanent_error.source == monitor::error_source::open_device);
    expect(!permanent_error.input_monitoring_access);
    expect(f.iokit.access_checks == 0);
    const auto opens = f.iokit.opens.load();
    f.wait_for_timer(30ms);
    expect(f.iokit.opens == opens);
  };

  "queue creation failure includes the input monitoring status without opening the device"_test = [] {
    for (const auto& [access, message, code] : {
             std::tuple{kIOHIDAccessTypeGranted,
                        "IOHIDQueueCreate (Input Monitoring access granted)",
                        kIOReturnError},
             std::tuple{kIOHIDAccessTypeDenied,
                        "IOHIDQueueCreate (Input Monitoring access denied)",
                        kIOReturnNotPermitted},
             std::tuple{kIOHIDAccessTypeUnknown,
                        "IOHIDQueueCreate (Input Monitoring access not determined)",
                        kIOReturnError},
         }) {
      fixture f;
      f.iokit.fail_queue_create = true;
      f.iokit.input_monitoring_access = access;
      notification<monitor::error_event> error;
      auto m = f.make_monitor({.observe_input_values = true}, {.error_occurred = error.callback()});
      const auto event = error.get();
      expect(event.source == monitor::error_source::create_input_queue);
      expect(event.code.get() == code);
      expect(event.input_monitoring_access == access);
      expect(event.message() == message);
      expect(f.iokit.access_checks == 1);
      expect(f.iokit.last_access_request == kIOHIDRequestTypeListenEvent);
      expect(f.iokit.queue_creates == 1);
      expect(f.iokit.opens == 0);
    }
  };

  "successful queues and report-only monitoring do not check input monitoring access"_test = [] {
    for (auto access : {kIOHIDAccessTypeDenied,
                        kIOHIDAccessTypeUnknown}) {
      for (bool observe_values : {false,
                                  true}) {
        fixture f;
        f.iokit.input_monitoring_access = access;
        notification<monitor::started_event> started;
        auto m = f.make_monitor({.observe_input_values = observe_values,
                                 .observe_input_reports = !observe_values},
                                {.started = started.callback()});
        started.get();
        expect(f.iokit.opens == 1);
        expect(f.iokit.queue_creates == (observe_values ? 1 : 0));
        expect(f.iokit.access_checks == 0);
      }
    }
  };

  "make rejects negative retry intervals without native setup or notifications"_test = [] {
    for (auto interval : {-1ms,
                          std::chrono::milliseconds::min()}) {
      fixture f;
      int can_open_calls = 0;
      int started_calls = 0;
      int error_calls = 0;
      auto native_capture = std::make_shared<int>(1);
      auto handler_capture = std::make_shared<int>(2);
      std::weak_ptr<int> weak_native = native_capture;
      std::weak_ptr<int> weak_handler = handler_capture;
      auto result = f.make_monitor_result({.open_retry_interval = interval,
                                           .can_open = [capture = std::move(native_capture), &can_open_calls](auto) {
                                             ++can_open_calls;
                                             return true;
                                           }},
                                          {.started = [capture = std::move(handler_capture), &started_calls](const auto&) {
                                             ++started_calls;
                                           },
                                           .error_occurred = [&](const auto&) {
                                             ++error_calls;
                                           }});
      expect_make_error(std::move(result),
                        monitor::make_error::invalid_retry_interval);
      expect(monitor::make_error_message(monitor::make_error::invalid_retry_interval) == "Invalid HID open retry interval");
      expect(weak_native.expired());
      expect(weak_handler.expired());
      f.sync_run_loop();
      f.sync_dispatcher();
      expect(can_open_calls == 0);
      expect(started_calls == 0);
      expect(error_calls == 0);
      expect(f.iokit.schedules == 0);
      expect(f.iokit.opens == 0);
      expect(f.iokit.queue_creates == 0);
    }
  };

  "oversized reports fail before opening"_test = [] {
    fixture f;
    f.iokit.max_input_report_size = 9 * 1024 * 1024;
    notification<monitor::error_event> size;
    auto m = f.make_monitor({.observe_input_values = false,
                             .observe_input_reports = true},
                            {.error_occurred = size.callback()});
    expect(size.get().source == monitor::error_source::report_size_limit);
    expect(f.iokit.opens == 0);
  };

  "filter initialization failure rolls back before publication"_test = [] {
    fixture f;
    notification<monitor::error_event> error;
    std::atomic<int> starts{0};
    auto m = f.make_monitor({.observe_input_values = false,
                             .observe_input_reports = true,
                             .input_report_filter_started = [] {
                               throw std::runtime_error("filter");
                             }},
                            {.started = [&](const auto&) {
                               ++starts;
                             },
                             .error_occurred = error.callback()});
    expect(error.get().source == monitor::error_source::input_report_filter_started);
    f.sync_run_loop();
    expect(starts == 0);
    expect(!f.iokit.native_open.load());
    expect(f.iokit.closes == 1);
  };

  "removal stops once and does not close twice during destruction"_test = [] {
    fixture f;
    notification<monitor::stopped_event> stopped;
    std::atomic<int> removed{0};
    auto m = f.make_monitor({}, {.stopped = stopped.callback(),
                                 .device_removed = [&] {
                                   ++removed;
                                 }});
    f.sync_run_loop();
    f.run_loop->enqueue(^{
      backend->remove();
      backend->remove();
    });
    expect(stopped.get().reason == monitor::stop_reason::device_removal);
    f.sync_dispatcher();
    m.reset();
    expect(removed == 1);
    expect(f.iokit.closes == 1);
  };

  "reports own their data and filter errors are typed"_test = [] {
    fixture f;
    notification<monitor::input_report> report;
    notification<monitor::error_event> error;
    auto m = f.make_monitor({.observe_input_values = false,
                             .observe_input_reports = true,
                             .input_report_filter = [](auto id,
                                                       auto) {
                               if (id == 2) {
                                 throw std::runtime_error("filter");
                               }
                               return true;
                             }},
                            {.input_report_arrived = report.callback(),
                             .error_occurred = error.callback()});
    f.sync_run_loop();
    f.run_loop->enqueue(^{
      backend->report(1);
      backend->report(2);
    });
    auto input = report.get();
    expect(error.get().source == monitor::error_source::input_report_filter);
    m.reset();
    expect(input.report->size() == 1_u);
    expect(input.report->front() == 42);
  };

  "completed input releases batch capacity including when handlers throw"_test = [] {
    for (bool throw_from_handler : {false,
                                    true}) {
      int errors = 0;
      fixture f([&](const auto& work) {
        try {
          work();
        } catch (const std::runtime_error&) {
          ++errors;
        }
      });
      int reports = 0;
      notification<monitor::started_event> started;
      auto m = f.make_monitor({.observe_input_values = false,
                               .observe_input_reports = true},
                              {.started = started.callback(),
                               .input_report_arrived = [&](const auto&) {
                                 ++reports;
                                 if (throw_from_handler) {
                                   throw std::runtime_error("input handler failed");
                                 }
                               }});
      started.get();
      // Each batch is below the pending limit, but the total exceeds it.
      // Capacity must be reusable after normal and exceptional delivery.
      for (int batch = 0; batch < 4; ++batch) {
        f.run_loop->enqueue(^{
          for (int i = 0; i < 32; ++i) {
            backend->report(1);
          }
        });
        f.sync_run_loop();
        f.sync_dispatcher();
      }
      expect(reports == 128);
      expect(errors == (throw_from_handler ? 128 : 0));
      expect(f.iokit.closes == 0);
      expect(f.iokit.native_open.load());
      m.reset();
      expect(f.iokit.closes == 1);
    }
  };

  "rejected input submissions release batch capacity"_test = [] {
    fixture f;
    notification<monitor::started_event> started;
    auto m = f.make_monitor({.observe_input_values = false,
                             .observe_input_reports = true},
                            {.started = started.callback()});
    started.get();
    {
      hid_monitor_test::submission_rejection rejected;
      f.run_loop->enqueue(^{
        // Without rollback, rejected posts would reach the backlog limit and
        // incorrectly trigger input-overrun cleanup on this observed device.
        for (int i = 0; i < 128; ++i) {
          backend->report(1);
        }
      });
      f.sync_run_loop();
      f.sync_run_loop();
      expect(rejected.count() == 128_u);
      expect(f.iokit.closes == 0);
      expect(f.iokit.native_open.load());
    }
    m.reset();
    expect(f.iokit.closes == 1);
  };

  "input overrun releases the device with bounded close retries"_test = [] {
    fixture f;
    notification<monitor::stopped_event> stopped;
    auto m = f.make_monitor({.open_options = kIOHIDOptionsTypeSeizeDevice,
                             .observe_input_values = false,
                             .observe_input_reports = true},
                            {.stopped = stopped.callback()});
    f.sync_run_loop();
    f.dispatcher_probe_sync([&](auto& probe) {
      auto entered = std::make_shared<std::promise<void>>();
      auto release = std::make_shared<std::promise<void>>();
      auto released = release->get_future().share();
      probe.enqueue_to_dispatcher([=] {
        entered->set_value();
        released.wait();
      });
      wait(entered->get_future());
      f.run_loop->enqueue(^{
        for (int i = 0; i < 70; ++i) {
          backend->report(1);
        }
      });
      f.sync_run_loop();
      release->set_value();
    });
    expect(stopped.get().reason == monitor::stop_reason::input_overrun);
    expect(!f.iokit.native_open.load());
  };

  "a terminated dispatcher prevents opening"_test = [] {
    fixture f;
    f.dispatcher->terminate();
    auto result = f.make_monitor_result();
    expect_make_error(std::move(result),
                      monitor::make_error::dispatcher_unavailable);
    f.sync_run_loop();
    expect(f.iokit.opens == 0);
    expect(f.iokit.queue_creates == 0);
  };

  "a busy dispatcher does not release a seized device"_test = [] {
    fixture f;
    auto m = f.make_monitor({.open_options = kIOHIDOptionsTypeSeizeDevice,
                             .observe_input_values = false});
    f.sync_run_loop();
    f.dispatcher_probe_sync([&](auto& probe) {
      auto entered = std::make_shared<std::promise<void>>();
      auto release = std::make_shared<std::promise<void>>();
      auto released = release->get_future().share();
      probe.enqueue_to_dispatcher([=] {
        entered->set_value();
        released.wait();
      });
      wait(entered->get_future());
      f.wait_for_timer(350ms);
      expect(f.iokit.closes == 0);
      expect(m->seized());
      release->set_value();
    });
  };

  "a notification handler can queue destruction after returning"_test = [] {
    fixture f;
    std::unique_ptr<monitor> m;
    auto done = std::make_shared<std::promise<void>>();
    f.dispatcher_probe_sync([&](auto& probe) {
      probe.enqueue_to_dispatcher([&] {
        m = f.make_monitor({.observe_input_values = false}, {.started = [&](const auto&) {
                             probe.enqueue_to_dispatcher([&m, done] {
                               m.reset();
                               done->set_value();
                             });
                           }});
      });
      wait(done->get_future());
    });
    expect(!m);
    expect(!f.iokit.native_open.load());
    expect(f.iokit.unschedules == 1);
  };

  "destruction waits for a handler already running on the dispatcher"_test = [] {
    fixture f;
    auto owner = std::make_unique<int>(0);
    std::atomic<bool> native_destroyed{false};
    auto native = std::make_shared<captured_resource>(owner.get(),
                                                      &native_destroyed);
    auto borrowed = native.get();
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto released = release->get_future().share();
    auto m = f.make_monitor({.observe_input_values = false,
                             .can_open = [native](auto) {
                               return true;
                             }},
                            {
                                .started = [=](const auto&) {
                                  entered->set_value();
                                  released.wait();
                                  ++*borrowed->owner;
                                },
                            });
    native.reset();
    wait(entered->get_future());
    auto deleting = std::async(std::launch::async, [&] {
      m.reset();
    });
    expect(deleting.wait_for(30ms) == std::future_status::timeout);
    expect(!native_destroyed.load());
    release->set_value();
    wait(std::move(deleting));
    expect(native_destroyed.load());
    expect(*owner == 2);
    expect(f.iokit.unschedules == 1);
  };

  "destruction rejects native continuations from a running value callback"_test = [] {
    fixture f;
    notification<monitor::started_event> started;
    auto m = f.make_monitor({.open_options = kIOHIDOptionsTypeSeizeDevice}, {.started = started.callback()});
    started.get();
    auto entered = std::make_shared<std::promise<void>>();
    auto release = std::make_shared<std::promise<void>>();
    auto released = release->get_future().share();
    f.iokit.on_queue_read = [&, entered, released] {
      if (f.iokit.queue_reads == 1024) {
        entered->set_value();
        released.wait();
      }
    };
    f.run_loop->enqueue(^{
      backend->values_remaining = 2050;
      backend->values_callback(backend->values_context,
                               kIOReturnSuccess,
                               nullptr);
    });
    wait(entered->get_future());
    {
      hid_monitor_test::completion_pause pause;
      auto deleting = std::async(std::launch::async, [&] {
        m.reset();
      });
      // The cleanup block is already queued behind the paused input callback.
      pause.wait_until_waiting();
      release->set_value();
      wait(std::move(deleting));
      expect(f.iokit.queue_reads == 1024);
      expect(f.iokit.closes == 1);
      expect(f.iokit.queue_unschedules == 1);
    }
    f.sync_run_loop();
    f.sync_dispatcher();
    expect(f.iokit.queue_reads == 1024);
  };

  "large value queues yield and drain without another native callback"_test = [] {
    fixture f;
    notification<int> drained;
    std::atomic<int> values{0};
    auto m = f.make_monitor({}, {
                                    .input_values_arrived = [&](const auto& input) {
                                      values += input.values->size();
                                      if (values == 2050) {
                                        drained.promise->set_value(values);
                                      }
                                    },
                                });
    f.sync_run_loop();
    f.run_loop->enqueue(^{
      backend->values_remaining = 2050;
      backend->values_callback(backend->values_context,
                               kIOReturnSuccess,
                               nullptr);
    });
    expect(drained.get() == 2050);
    expect(f.iokit.queue_reads == 2050);
  };

  "an oversized value batch releases the native connection"_test = [] {
    fixture f;
    notification<monitor::stopped_event> stopped;
    auto m = f.make_monitor({}, {.stopped = stopped.callback()});
    f.sync_run_loop();
    f.run_loop->enqueue(^{
      backend->value_length = 9 * 1024 * 1024;
      backend->values_remaining = 1;
      backend->values_callback(backend->values_context,
                               kIOReturnSuccess,
                               nullptr);
    });
    expect(stopped.get().reason == monitor::stop_reason::input_overrun);
    expect(!f.iokit.native_open.load());
  };

  "automatic release retries a transient close error"_test = [] {
    fixture f;
    notification<monitor::stopped_event> stopped;
    auto m = f.make_monitor({}, {.stopped = stopped.callback()});
    f.sync_run_loop();
    f.run_loop->enqueue(^{
      backend->close_result = kIOReturnError;
      backend->on_close = [] {
        backend->close_result = kIOReturnSuccess;
      };
      backend->value_length = 9 * 1024 * 1024;
      backend->values_remaining = 1;
      backend->values_callback(backend->values_context,
                               kIOReturnSuccess,
                               nullptr);
    });
    expect(stopped.get().reason == monitor::stop_reason::input_overrun);
    expect(f.iokit.closes == 2);
    expect(!f.iokit.native_open.load());
  };

  "close errors still complete queue and callback cleanup before returning"_test = [] {
    fixture f;
    auto m = f.make_monitor({.observe_input_values = true,
                             .observe_input_reports = true});
    f.sync_run_loop();
    f.iokit.close_result = kIOReturnError;
    m.reset();
    expect(f.iokit.closes == 1);
    expect(f.iokit.queue_unschedules == 1);
    expect(f.iokit.unschedules == 1);
    expect(f.iokit.report_callback == nullptr);
    expect(f.iokit.removal_callback == nullptr);
  };

  "destruction on the native run loop or in notification handlers aborts"_test = [argv] {
    for (auto mode : {"--native-destruction",
                      "--initial-destruction",
                      "--input-destruction"}) {
      pid_t child;
      char* args[]{argv[0],
                   const_cast<char*>(mode),
                   nullptr};
      expect(posix_spawn(&child,
                         argv[0],
                         nullptr,
                         nullptr,
                         args,
                         environ) == 0);
      int result = 0;
      expect(waitpid(child,
                     &result,
                     0) == child);
      expect(WIFSIGNALED(result));
      expect(WTERMSIG(result) == SIGABRT);
    }
  };
}
