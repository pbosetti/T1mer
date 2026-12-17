/*
  _____ _
 |_   _/ |_ __ ___   ___ _ __
   | | | | '_ ` _ \ / _ \ '__|
   | | | | | | | | |  __/ |
   |_| |_|_| |_| |_|\___|_|

Periodic timed loop (header-only)
Author: Paolo Bosetti
License: MIT

Every cycle ends on an absolute deadline (no drift), reached in two steps:
1. an OS sleep until (deadline - spin margin):
   * Linux:   clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME), timer slack 1 ns
   * macOS:   mach_wait_until()
   * Windows: high-resolution waitable timer
2. a busy-wait on the steady clock up to the deadline (only if the spin margin
   is set; it trades CPU time for a much lower wake-up jitter).

enable_rt_scheduler() raises the calling thread to the best real-time class
of the OS:
   * Linux:   SCHED_FIFO + mlockall, only on PREEMPT_RT kernels
   * macOS:   Mach time-constraint policy (no root needed)
   * Windows: REALTIME_PRIORITY_CLASS + THREAD_PRIORITY_TIME_CRITICAL (Admin)
*/
#ifndef T1MER_HPP
#define T1MER_HPP

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/utsname.h>
#include <time.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <sys/resource.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION // older SDKs
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION // SDK < Win11
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
#else
#error "T1mer supports Linux, macOS and Windows only"
#endif

// clang-format off
/*
Time scheme (TET = Task Execution Time, between two consecutive wait() calls):

          Dt                           Dt
├──────────────────────────►├──────────────────────────►│
│                           │                           │
│ TET              spin     │                           │
├───────►│        ├────────►│                           │
▼────────┼──────────────────▼───────────────────────────▼─────────────┐
│########│::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::│
│########│::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::│
└────────┼───────────────────────────────────┬────────────────────────┘
         │            Dt_max                 │
         ├──────────────────────────────────►│
 */
// clang-format on

/// @brief Exception thrown by T1mer on configuration or timing errors.
class T1merError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

namespace T1merDetail {
template <typename T> struct IsDuration : std::false_type {};
template <typename Rep, typename Period>
struct IsDuration<std::chrono::duration<Rep, Period>> : std::true_type {};

/// @brief Any std::chrono::duration specialization.
template <typename T>
concept ChronoDuration = IsDuration<T>::value;
} // namespace T1merDetail

/**
 * @brief Periodic timer for fixed-rate loops.
 *
 * @tparam Unit time unit used by dt() and stats() (default: seconds as double).
 *         Values are always reported as double, so integer units such as
 *         std::chrono::milliseconds are not truncated.
 * @tparam EnableStats if true, collect running statistics on cycle times.
 *
 * Typical usage:
 * @code
 * T1mer<std::chrono::milliseconds, true> t(10ms, 11ms);
 * try {
 *   t.enable_rt_scheduler();
 * } catch (const T1merError &) {
 *   t.set_spin_margin(200us); // no RT class available: spin instead
 * }
 * t.start();
 * while (running) {
 *   do_work();
 *   t.wait_throw();
 * }
 * @endcode
 */
template <T1merDetail::ChronoDuration Unit = std::chrono::duration<double>,
          bool EnableStats = false>
class T1mer {
public:
  /// @brief Outcome of a wait() call.
  enum class Status {
    ok,                ///< woken up on time
    max_wait_exceeded, ///< cycle time exceeded max_wait
    interrupted        ///< sleep interrupted by a signal
  };

  /// @brief Running statistics on cycle times, expressed in Unit.
  struct Stats {
    std::size_t n = 0; ///< number of on-time cycles in mean/sd
    double min = std::numeric_limits<double>::infinity(); ///< min cycle time
    double max = 0;                                       ///< max cycle time
    double mean = 0;                                      ///< mean cycle time
    double sd = 0;       ///< standard deviation of cycle time
    double tet = 0;      ///< last task execution time
    double mean_tet = 0; ///< mean task execution time
  };

  /*
    _     _  __                      _
   | |   (_)/ _| ___        ___ _   _| | ___
   | |   | | |_ / _ \_____ / __| | | | |/ _ \
   | |___| |  _|  __/_____| (__| |_| | |  __/
   |_____|_|_|  \___|      \___|\__, |_|\___|
                                |___/
  */

  /**
   * @brief Construct a stopped timer.
   * @param interval loop period (must be at least 1 µs)
   * @param max_wait maximum tolerated cycle time (must be >= interval)
   * @throw T1merError on invalid arguments
   */
  T1mer(T1merDetail::ChronoDuration auto interval,
        T1merDetail::ChronoDuration auto max_wait)
      : _interval(std::chrono::duration_cast<Clock::duration>(interval)),
        _max_wait(std::chrono::duration_cast<Clock::duration>(max_wait)) {
    if (_interval < std::chrono::microseconds(1))
      throw T1merError("T1mer: interval must be at least 1 µs");
    if (_max_wait < _interval)
      throw T1merError("T1mer: max_wait must not be shorter than interval");
  }

  /// @brief Stop the timer and release the system resources.
  ~T1mer() { stop(); }

  // The timer may own an OS handle: neither copyable nor movable
  T1mer(const T1mer &) = delete;
  T1mer &operator=(const T1mer &) = delete;

  /*
    __  __      _   _               _
   |  \/  | ___| |_| |__   ___   __| |___
   | |\/| |/ _ \ __| '_ \ / _ \ / _` / __|
   | |  | |  __/ |_| | | | (_) | (_| \__ \
   |_|  |_|\___|\__|_| |_|\___/ \__,_|___/
  */

  /// @brief Human-readable description of the timer configuration.
  [[nodiscard]] std::string description() const {
    std::ostringstream ss;
    ss << "Interval: " << to_seconds(_interval) << " s\n"
       << "Max wait: " << to_seconds(_max_wait) << " s\n"
       << "Spin margin: " << to_seconds(_spin_margin) << " s\n";
    return ss.str();
  }

  /**
   * @brief Raise the calling thread to the real-time class of the OS.
   *
   * - Linux: only on PREEMPT_RT kernels, lock memory and switch to SCHED_FIFO
   * - macOS: Mach time-constraint policy sized on the interval
   * - Windows: REALTIME_PRIORITY_CLASS and THREAD_PRIORITY_TIME_CRITICAL
   *
   * Call it from the thread that will call wait().
   * @param priority SCHED_FIFO priority (1-99, Linux only)
   * @throw T1merError if not supported by the kernel or not permitted
   */
  void enable_rt_scheduler([[maybe_unused]] int priority = 80) {
#if defined(__linux__)
    // On a plain PREEMPT kernel SCHED_FIFO does not bound latency: rely on
    // timer slack and spin margin instead
    utsname u{};
    if (uname(&u) != 0 || std::strstr(u.version, "PREEMPT_RT") == nullptr)
      throw T1merError("T1mer: kernel is not PREEMPT_RT");
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
      throw T1merError(std::string("T1mer: mlockall: ") +
                       std::strerror(errno));
    prefault_stack();
    sched_param param{};
    param.sched_priority = priority;
    if (const int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param))
      throw T1merError(std::string("T1mer: failed to set SCHED_FIFO: ") +
                       std::strerror(rc));
#elif defined(__APPLE__)
    using namespace std::chrono;
    // Kernel bounds for computation are [50 µs, 50 ms]
    const auto comp = std::clamp<Clock::duration>(_interval / 2, 50us, 50ms);
    thread_time_constraint_policy_data_t policy{
        .period = to_mach_ticks32(_interval),
        .computation = to_mach_ticks32(comp),
        .constraint = to_mach_ticks32(std::max(_interval, comp)),
        .preemptible = TRUE};
    const kern_return_t kr = thread_policy_set(
        pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
        reinterpret_cast<thread_policy_t>(&policy),
        THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (kr != KERN_SUCCESS)
      throw T1merError(std::string("T1mer: thread_policy_set: ") +
                       mach_error_string(kr));
    prefault_stack();
#elif defined(_WIN32)
#ifdef PROCESS_POWER_THROTTLING_CURRENT_VERSION
    // Best effort (Win10 1709+): keep P-cores and our timer resolution even
    // when the window is minimized
    PROCESS_POWER_THROTTLING_STATE pt{
        .Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        .ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED |
                       PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION,
        .StateMask = 0};
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt,
                          sizeof(pt));
#endif
    if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL))
      throw T1merError("T1mer: SetThreadPriority failed (" +
                       std::to_string(GetLastError()) + ")");
    // Without Administrator rights Windows silently grants HIGH instead
    if (!SetPriorityClass(GetCurrentProcess(), REALTIME_PRIORITY_CLASS) ||
        GetPriorityClass(GetCurrentProcess()) != REALTIME_PRIORITY_CLASS)
      throw T1merError("T1mer: REALTIME_PRIORITY_CLASS needs Administrator");
#endif
  }

  /**
   * @brief Start the timer and reset the statistics.
   * @throw T1merError if the system timer cannot be created
   */
  void start() {
    stop();
    _stats = {};
    _m2 = 0;
    _dt = Clock::duration::zero();
    _first = true;
#if defined(__linux__)
    // SCHED_OTHER threads get 50 µs of slack by default (RT threads get none)
    prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
#elif defined(__APPLE__)
    // Background processes (launchd services, CI runners) get timer leeway
    // proportional to the timeout, so cycles last about twice the interval
    setpriority(PRIO_DARWIN_PROCESS, 0, 0);
#elif defined(_WIN32)
    _htimer = CreateWaitableTimerExW(nullptr, nullptr,
                                     CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     TIMER_ALL_ACCESS);
    if (!_htimer)
      throw T1merError("T1mer: CreateWaitableTimerExW failed (" +
                       std::to_string(GetLastError()) + ")");
#endif
    _last = Clock::now();
    _next = _last + _interval;
    _started = true;
  }

  /// @brief Stop the timer; statistics remain available until next start().
  void stop() noexcept {
    if (!_started)
      return;
#ifdef _WIN32
    CloseHandle(_htimer);
    _htimer = nullptr;
#endif
    _started = false;
  }

  /**
   * @brief Sleep until the next tick.
   * @return Status::ok on success, otherwise the kind of timing fault
   * @throw T1merError if the timer is not started or the sleep fails
   */
  [[nodiscard]] Status wait() {
    if (!_started)
      throw T1merError("T1mer: not started");
    const auto pre_sleep = Clock::now();
    Status status = sleep();
    const auto now = Clock::now();
    _dt = now - _last;
    if (_dt > _max_wait && status == Status::ok)
      status = Status::max_wait_exceeded;
    if constexpr (EnableStats)
      update_stats(as_unit(_dt), as_unit(pre_sleep - _last), status);
    _last = now;
    return status;
  }

  /**
   * @brief Like wait(), but throw on any timing fault.
   * @throw T1merError describing the fault
   */
  void wait_throw() {
    switch (wait()) {
    case Status::ok:
      return;
    case Status::max_wait_exceeded: {
      std::ostringstream ss;
      ss << "T1mer: cycle time " << to_seconds(_dt) << " s exceeded maximum "
         << to_seconds(_max_wait) << " s";
      throw T1merError(ss.str());
    }
    case Status::interrupted:
      throw T1merError("T1mer: sleep interrupted by signal");
    }
  }

  /*
      _
     / \   ___ ___ ___  ___ ___  ___  _ __ ___
    / _ \ / __/ __/ _ \/ __/ __|/ _ \| '__/ __|
   / ___ \ (_| (_|  __/\__ \__ \ (_) | |  \__ \
  /_/   \_\___\___\___||___/___/\___/|_|  |___/
  */

  /// @brief Duration of the last cycle, in Unit.
  [[nodiscard]] double dt() const { return as_unit(_dt); }

  /**
   * @brief Busy-wait the last part of each cycle instead of sleeping.
   *
   * The OS sleep ends margin before the deadline, then the thread spins on
   * the steady clock. It removes most of the wake-up latency of the OS at the
   * cost of one core busy for margin per cycle.
   * @param margin spin time per cycle (0, the default, disables spinning)
   * @throw T1merError if margin is negative
   */
  void set_spin_margin(T1merDetail::ChronoDuration auto margin) {
    if (margin < margin.zero())
      throw T1merError("T1mer: spin margin must not be negative");
    _spin_margin = std::chrono::duration_cast<Clock::duration>(margin);
  }

  /// @brief Running statistics, in Unit (only if EnableStats is true).
  [[nodiscard]] Stats stats() const
    requires EnableStats
  {
    Stats s = _stats;
    s.sd = s.n > 1 ? std::sqrt(_m2 / static_cast<double>(s.n - 1)) : 0.0;
    return s;
  }

private:
  using Clock = std::chrono::steady_clock;

  Clock::duration _interval;
  Clock::duration _max_wait;
  Clock::duration _spin_margin{}; // busy-wait time before each deadline
  Clock::duration _dt{};          // duration of last cycle
  Clock::time_point _last{};      // wake-up time of previous cycle
  Clock::time_point _next{};      // absolute deadline of next tick
  bool _started = false;
  bool _first = true; // first cycle is not included in stats
  Stats _stats{};
  double _m2 = 0; // Welford's sum of squared deviations
#ifdef _WIN32
  HANDLE _htimer = nullptr; // high-resolution waitable timer
#endif

  // Convert to double count of Unit
  static double as_unit(Clock::duration d) {
    return std::chrono::duration<double, typename Unit::period>(d).count();
  }

  // Convert to double seconds (for messages)
  static double to_seconds(Clock::duration d) {
    return std::chrono::duration<double>(d).count();
  }

  // Sleep to (deadline - spin margin), spin to deadline, schedule next tick
  Status sleep() {
    const Status status = sleep_until(_next - _spin_margin);
    if (status == Status::ok)
      while (Clock::now() < _next) {
      } // also absorbs early wake-ups of the OS timer
    _next += _interval;
    // After an overrun, re-sync instead of firing a burst of catch-up ticks
    if (const auto now = Clock::now(); _next <= now)
      _next = now + _interval;
    return status;
  }

  // OS-specific sleep until t
  Status sleep_until(Clock::time_point t) {
#if defined(__linux__)
    // std::chrono::steady_clock is CLOCK_MONOTONIC on Linux
    const timespec deadline = to_timespec(t.time_since_epoch());
    const int rc =
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, nullptr);
    if (rc != 0 && rc != EINTR)
      throw T1merError(std::string("T1mer: clock_nanosleep: ") +
                       std::strerror(rc));
    return rc == EINTR ? Status::interrupted : Status::ok;
#elif defined(__APPLE__)
    // steady_clock and mach_absolute_time() may differ after a system sleep:
    // only the time left is converted, never the absolute deadline
    const auto left = t - Clock::now();
    if (left <= left.zero())
      return Status::ok;
    const kern_return_t kr =
        mach_wait_until(mach_absolute_time() + to_mach_ticks(left));
    if (kr == KERN_ABORTED)
      return Status::interrupted;
    if (kr != KERN_SUCCESS)
      throw T1merError(std::string("T1mer: mach_wait_until: ") +
                       mach_error_string(kr));
    return Status::ok;
#elif defined(_WIN32)
    // Absolute due times follow the wall clock: use the relative time left,
    // in 100 ns units (negative means relative)
    using namespace std::chrono;
    const auto left = duration_cast<duration<LONGLONG, std::ratio<1, 10'000'000>>>(
        t - Clock::now());
    if (left.count() <= 0)
      return Status::ok;
    LARGE_INTEGER due{};
    due.QuadPart = -left.count();
    if (!SetWaitableTimer(_htimer, &due, 0, nullptr, nullptr, FALSE) ||
        WaitForSingleObject(_htimer, INFINITE) != WAIT_OBJECT_0)
      throw T1merError("T1mer: waitable timer failed (" +
                       std::to_string(GetLastError()) + ")");
    return Status::ok;
#endif
  }

#ifdef __linux__
  static timespec to_timespec(Clock::duration d) {
    using namespace std::chrono;
    const auto s = floor<seconds>(d);
    return {.tv_sec = static_cast<time_t>(s.count()),
            .tv_nsec =
                static_cast<long>(duration_cast<nanoseconds>(d - s).count())};
  }
#endif

#ifdef __APPLE__
  // Convert a duration to mach_absolute_time() ticks
  static std::uint64_t to_mach_ticks(Clock::duration d) {
    static const mach_timebase_info_data_t tb = [] {
      mach_timebase_info_data_t info{};
      mach_timebase_info(&info);
      return info;
    }();
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(d);
    return static_cast<std::uint64_t>(ns.count()) * tb.denom / tb.numer;
  }

  // Same, saturated to the 32 bits of the thread policy fields
  static std::uint32_t to_mach_ticks32(Clock::duration d) {
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(
        to_mach_ticks(d), std::numeric_limits<std::uint32_t>::max()));
  }
#endif

#ifndef _WIN32
  // Touch 64 KiB of stack now, so that later cycles do not page-fault on it
  static void prefault_stack() {
    volatile unsigned char buf[64 * 1024];
    for (std::size_t i = 0; i < sizeof(buf); i += 4096)
      buf[i] = 0;
  }
#endif

  // Update running statistics (Welford's algorithm). The first cycle is
  // skipped (it includes setup time) and so are interrupted cycles (not a
  // real measurement); min/max include late cycles, while mean/sd/mean_tet
  // only include on-time ones.
  void update_stats(double dt, double tet, Status status) {
    _stats.tet = tet;
    if (_first) {
      _first = false;
      return;
    }
    if (status == Status::interrupted)
      return;
    _stats.min = std::min(_stats.min, dt);
    _stats.max = std::max(_stats.max, dt);
    if (status != Status::ok)
      return;
    const double n = static_cast<double>(++_stats.n);
    const double delta = dt - _stats.mean;
    _stats.mean += delta / n;
    _m2 += delta * (dt - _stats.mean);
    _stats.mean_tet += (tet - _stats.mean_tet) / n;
  }
};

#endif // T1MER_HPP
