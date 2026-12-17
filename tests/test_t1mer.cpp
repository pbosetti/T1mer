#include <t1mer.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <thread>

#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#endif

using namespace std::chrono_literals;
using Catch::Approx;

// Timing assertions are loose on purpose: CI runners are noisy.

TEST_CASE("constructor validates arguments", "[T1mer]") {
  CHECK_THROWS_AS(T1mer<>(0ns, 1ms), T1merError);
  CHECK_THROWS_AS(T1mer<>(10ms, 5ms), T1merError);
  CHECK_NOTHROW(T1mer<>(10ms, 10ms));
  CHECK_NOTHROW(T1mer<>(std::chrono::duration<double>(0.01), 1s));
}

TEST_CASE("description reports configuration in seconds", "[T1mer]") {
  T1mer<> t(10ms, 20ms);
  CHECK(t.description() == "Interval: 0.01 s\nMax wait: 0.02 s\nSpin margin: 0 s\n");
}

TEST_CASE("wait before start throws", "[T1mer]") {
  T1mer<> t(10ms, 20ms);
  CHECK_THROWS_AS(t.wait(), T1merError);
}

TEST_CASE("on-time cycles and statistics", "[T1mer]") {
  T1mer<std::chrono::milliseconds, true> t(10ms, 200ms);
  t.start();
  for (int i = 0; i < 21; ++i)
    REQUIRE(t.wait() == decltype(t)::Status::ok);
  t.stop();

  const auto s = t.stats();
  CHECK(s.n == 20); // first cycle is skipped
  CHECK(s.min <= s.mean);
  CHECK(s.mean <= s.max);
  CHECK(s.sd >= 0.0);
  CHECK(t.dt() > 0.0); // reported in ms, not truncated

  t.start(); // restart resets statistics
  CHECK(t.stats().n == 0);
}

TEST_CASE("spin margin", "[T1mer]") {
  T1mer<std::chrono::milliseconds, true> t(10ms, 200ms);
  CHECK_THROWS_AS(t.set_spin_margin(-1us), T1merError);
  t.set_spin_margin(1ms);
  CHECK(t.description().find("Spin margin: 0.001 s") != std::string::npos);
  t.start();
  for (int i = 0; i < 11; ++i)
    REQUIRE(t.wait() == decltype(t)::Status::ok);
}

// Accuracy depends on the machine: macOS CI VMs stretch timed sleeps, so CI
// runs [timing] as a warning there
TEST_CASE("mean cycle time matches interval", "[T1mer][timing]") {
  for (const auto spin : {0us, 1000us}) {
    CAPTURE(spin.count());
    T1mer<std::chrono::milliseconds, true> t(10ms, 200ms);
    t.set_spin_margin(spin);
    t.start();
    for (int i = 0; i < 21; ++i)
      (void)t.wait();
    CHECK(t.stats().mean == Approx(10.0).margin(3.0));
  }
}

TEST_CASE("overrunning task exceeds max_wait", "[T1mer]") {
  T1mer<> t(10ms, 20ms);
  t.start();
  std::this_thread::sleep_for(50ms);
  CHECK(t.wait() == T1mer<>::Status::max_wait_exceeded);
  CHECK(t.dt() >= 0.05);
  CHECK_THROWS_AS([&] {
    std::this_thread::sleep_for(50ms);
    t.wait_throw();
  }(), T1merError);
}

#ifndef _WIN32
TEST_CASE("signal interrupts wait", "[T1mer][signal]") {
  struct sigaction sa{}, old{};
  sa.sa_handler = [](int) {};
  sigemptyset(&sa.sa_mask);
  sigaction(SIGUSR1, &sa, &old);

  T1mer<> t(200ms, 1s);
  t.start();
  const pthread_t self = pthread_self();
  std::thread killer([self] {
    std::this_thread::sleep_for(20ms);
    pthread_kill(self, SIGUSR1);
  });

  CHECK(t.wait() == T1mer<>::Status::interrupted);
  killer.join();
  t.stop();
  sigaction(SIGUSR1, &old, nullptr);
}

#endif
