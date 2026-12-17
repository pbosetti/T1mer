/*
T1mer smoke test: runs a timed loop and prints one CSV row per cycle on
stdout (diagnostics go to stderr), for assessing timing performance.

Usage: t1mer_smoke [period_s=0.01] [cycles=0] [spin_us=0]
       (cycles 0: until Ctrl-C; spin_us: busy-wait margin per cycle)

Each cycle simulates a task taking 20% of the period.
*/
#include <t1mer.hpp>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>

static volatile std::sig_atomic_t Running = 1;

int main(int argc, const char *argv[]) {
  using namespace std::chrono;

  const double period = argc > 1 ? std::atof(argv[1]) : 0.01;
  const long cycles = argc > 2 ? std::atol(argv[2]) : 0;
  const long spin_us = argc > 3 ? std::atol(argv[3]) : 0;
  if (period <= 0 || cycles < 0 || spin_us < 0) {
    std::cerr << "Usage: " << argv[0]
              << " [period_s=0.01] [cycles=0] [spin_us=0]\n";
    return EXIT_FAILURE;
  }
  std::signal(SIGINT, [](int) { Running = 0; });

  T1mer<duration<double>, true> t(duration<double>(period),
                                  duration<double>(period * 10));
  t.set_spin_margin(microseconds(spin_us));
  try {
    t.enable_rt_scheduler();
  } catch (const T1merError &e) {
    std::cerr << "Warning: " << e.what() << '\n';
  }
  std::cerr << t.description();

  const auto task = duration<double>(period * 0.2);
  std::cout << "n,dt,min,max,mean,sd,tet,status\n";
  t.start();
  for (long i = 1; Running && (cycles == 0 || i <= cycles); ++i) {
    // Simulated task: busy-wait, since sleep_for rounds up to 15.6 ms on Windows
    for (const auto t0 = steady_clock::now(); steady_clock::now() - t0 < task;) {
    }
    const auto status = t.wait();
    const auto s = t.stats();
    std::cout << i << ',' << t.dt() << ',' << s.min << ',' << s.max << ','
              << s.mean << ',' << s.sd << ',' << s.tet << ','
              << static_cast<int>(status) << std::endl;
  }
  t.stop();

  const auto s = t.stats();
  std::cerr << "\nOn-time cycles: " << s.n << '\n'
            << "Min time:       " << s.min << " s\n"
            << "Max time:       " << s.max << " s\n"
            << "Mean time:      " << s.mean << " s\n"
            << "Std deviation:  " << s.sd << " s\n"
            << "Mean TET:       " << s.mean_tet << " s\n";
  return EXIT_SUCCESS;
}
