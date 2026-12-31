#include <boost/ut.hpp>
#include <pqrs/osx/iokit_hid_device_events_monitor.hpp>

template <typename T, typename Error>
void expect_make_error(std::expected<T, Error> result, Error error) {
  boost::ut::expect(!result);
  if (!result) {
    boost::ut::expect(result.error() == error);
  }
}

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;
  using monitor = pqrs::osx::iokit_hid_device_events_monitor;

  "make rejects missing device and dispatcher"_test = [] {
    expect_make_error(monitor::make({}),
                      monitor::make_error::invalid_device);
    auto source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(source);
    monitor::initialize_shared_run_loop_thread(pqrs::cf::run_loop_thread::failure_policy::abort);
    expect_make_error(monitor::make({.dispatcher = dispatcher}),
                      monitor::make_error::invalid_device);
    dispatcher->terminate();
    monitor::terminate_shared_run_loop_thread();
  };

  "failed make releases handler captures before returning"_test = [] {
    auto capture = std::make_shared<int>(42);
    std::weak_ptr<int> weak = capture;
    auto m = monitor::make({.handlers = {.started = [capture = std::move(capture)](const auto&) {}}});
    expect_make_error(std::move(m),
                      monitor::make_error::invalid_device);
    expect(weak.expired());
  };
}
