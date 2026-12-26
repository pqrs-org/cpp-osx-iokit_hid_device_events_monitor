#include <boost/ut.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;
  using monitor = pqrs::osx::iokit_hid_device_events_monitor;

  "make rejects missing device and dispatcher"_test = [] {
    expect(!monitor::make({}));
    auto source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(source);
    monitor::initialize_shared_run_loop_thread(pqrs::cf::run_loop_thread::failure_policy::abort);
    expect(!monitor::make({.dispatcher = dispatcher}));
    dispatcher->terminate();
    monitor::terminate_shared_run_loop_thread();
  };

  "failed make releases handler captures before returning"_test = [] {
    auto capture = std::make_shared<int>(42);
    std::weak_ptr<int> weak = capture;
    auto m = monitor::make({.handlers = {.started = [capture = std::move(capture)](const auto&) {}}});
    expect(!m);
    expect(weak.expired());
  };
}
