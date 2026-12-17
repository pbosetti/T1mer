# T1mer

[![CI](https://github.com/pbosetti/T1mer/actions/workflows/ci.yml/badge.svg)](https://github.com/pbosetti/T1mer/actions/workflows/ci.yml)

A header-only C++20 periodic timer for fixed-rate control loops on Linux,
macOS and Windows. It wakes your loop at a steady rate, tells you when a cycle ran late,
and can collect running statistics on cycle and task execution times.

```cpp
#include <t1mer.hpp>
using namespace std::chrono_literals;

T1mer<std::chrono::milliseconds, true> t(10ms, 11ms); // 100 Hz, 1 ms tolerance
t.start();
while (running) {
  do_work();
  t.wait_throw(); // sleep until the next tick, throw on timing faults
}
auto s = t.stats(); // min, max, mean, sd of the cycle time (ms)
```

- Header-only: a single file, [include/t1mer.hpp](include/t1mer.hpp).
- No dependencies outside the C++20 standard library and the OS API.
- Drift-free: every cycle ends on an absolute deadline, using the best sleep
  of each OS, plus an optional busy-wait for sub-microsecond jitter.
- No signals and no process-wide resources: many timers can run at once.
- One call to raise the loop thread to the real-time class of the OS.
- Optional statistics computed with Welford's algorithm, so memory use stays
  constant no matter how many cycles you run.
- MIT licensed.

## Contents

- [Requirements](#requirements)
- [Getting it into your project](#getting-it-into-your-project)
- [CMake options](#cmake-options)
- [How it works](#how-it-works)
- [API](#api)
- [Statistics](#statistics)
- [Caveats](#caveats)
- [Real-time scheduling](#real-time-scheduling)
- [Smoke test and performance assessment](#smoke-test-and-performance-assessment)
- [Building and running the tests](#building-and-running-the-tests)
- [License](#license)

## Requirements

- A C++20 compiler. CI uses Clang; recent GCC versions work as well.
- CMake 3.24 or later.
- Linux, macOS or Windows 10 1803 or later (high-resolution waitable timers).

## Getting it into your project

### With FetchContent (recommended)

```cmake
include(FetchContent)
FetchContent_Declare(
  T1mer
  GIT_REPOSITORY https://github.com/YOUR_ACCOUNT/T1mer.git
  GIT_TAG        v1.0.0
  GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(T1mer)

target_link_libraries(my_app PRIVATE T1mer::T1mer)
```

`T1mer::T1mer` is an `INTERFACE` target. Linking it adds the include
directory and the C++20 requirement. Tests and the smoke executable are
**off by default**, so pulling in T1mer builds nothing extra and does not
download Catch2.

### With add_subdirectory

```cmake
add_subdirectory(external/T1mer)
target_link_libraries(my_app PRIVATE T1mer::T1mer)
```

### By copying the header

Copy `include/t1mer.hpp` into your project.

## CMake options

| Option              | Default | Effect                                                              |
|---------------------|---------|---------------------------------------------------------------------|
| `T1MER_BUILD_TESTS` | `OFF`   | Fetch Catch2 v3 and build the `t1mer_tests` unit tests              |
| `T1MER_BUILD_SMOKE` | `OFF`   | Build the `t1mer_smoke` CSV executable                              |

## How it works

Each loop iteration has two phases. First your task runs; this is the *task
execution time* (TET). Then `wait()` sleeps until the next tick. The time
between two consecutive wake-ups is the *cycle time* `dt`. It should be close
to `interval` and must never exceed `max_wait`.

```
          Dt                           Dt
├──────────────────────────►├──────────────────────────►│
│ TET              spin     │                           │
├───────►│        ├────────►│                           │
▼────────┼──────────────────▼───────────────────────────▼──────┐
│########│:::::::::::::::::::::::::::::::::::::::::::::::::::::│
└────────┼───────────────────────────────────┬─────────────────┘
         │            Dt_max                 │
         ├──────────────────────────────────►│
```

### Sleeping to an absolute deadline

`start()` sets the first deadline to `now + interval`. Each `wait()` reaches
the deadline in two steps, then moves it forward by `interval`:

1. An OS sleep until `deadline - spin_margin`:
   - Linux: `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, ...)`, with the
     thread's timer slack reduced to 1 ns by `start()`;
   - macOS: `mach_wait_until()`; `start()` also clears the background state
     of the process (`setpriority(PRIO_DARWIN_PROCESS, 0, 0)`), which would
     otherwise stretch every sleep through timer coalescing;
   - Windows: a high-resolution waitable timer.
2. A busy-wait on `std::chrono::steady_clock` up to the deadline. With the
   default spin margin of 0 it only absorbs early wake-ups of the OS timer.

Because the deadlines are absolute, errors do not accumulate (no drift), and
a slow cycle does not shift the cycles that follow it. After an overrun the
deadline is re-synchronised to `now + interval`, so the loop does not fire a
burst of catch-up cycles.

### Spin margin

`set_spin_margin(200us)` ends the OS sleep 200 µs early and busy-waits the
rest. This removes most of the wake-up latency of the OS, at the cost of one
core busy for the margin in every cycle. It is the best option when no
real-time class is available (no PREEMPT-RT kernel, no Administrator rights).
Choose a margin a little larger than the worst wake-up latency you measure
with the smoke test.

## API

Everything is declared at global scope in `t1mer.hpp`.

### `template <ChronoDuration Unit = std::chrono::duration<double>, bool EnableStats = false> class T1mer`

- `Unit`: the unit in which `dt()` and `stats()` report their values. Values
  are always `double`, so `std::chrono::milliseconds` reports `10.003`, not
  `10`.
- `EnableStats`: when `true`, collect statistics. When `false`, `stats()` is
  not available and nothing is computed.

| Member                                  | Description |
|-----------------------------------------|-------------|
| `T1mer(interval, max_wait)`             | Takes any `std::chrono::duration`. Throws `T1merError` if `interval < 1 µs` or `max_wait < interval`. The timer is created stopped. |
| `~T1mer()`                              | Calls `stop()`. The class is neither copyable nor movable. |
| `std::string description() const`      | Returns `"Interval: … s\nMax wait: … s\nSpin margin: … s\n"`. |
| `void enable_rt_scheduler(int prio = 80)`| Raises the calling thread to the real-time class of the OS; see [Real-time scheduling](#real-time-scheduling). Throws `T1merError` if not supported or not permitted. |
| `void set_spin_margin(margin)`          | Busy-wait the last `margin` of each cycle (any `std::chrono::duration`, default 0). Throws if negative. |
| `void start()`                          | Sets the first deadline and resets the statistics. Calling it on a running timer restarts it. |
| `void stop() noexcept`                  | Stops the timer and releases the OS handle (Windows). The statistics remain readable. |
| `Status wait()`                         | Sleeps until the next tick and returns a `Status`. Throws `T1merError` if the timer has not been started. |
| `void wait_throw()`                     | Like `wait()`, but throws `T1merError` on any status other than `ok`. |
| `double dt() const`                     | Returns the duration of the last cycle, in `Unit`. |
| `Stats stats() const`                   | Returns the running statistics. Only available when `EnableStats` is `true`. |

### `T1mer::Status`

| Value               | Meaning |
|---------------------|---------|
| `ok`                | Woke up on the deadline, and `dt <= max_wait`. |
| `max_wait_exceeded` | The whole cycle took longer than `max_wait`, usually because the task overran. |
| `interrupted`       | A signal handler woke the sleep (for example `SIGINT` from Ctrl-C; Linux and macOS only). The deadline still moves forward. |

Use `wait()` when you want to handle faults yourself, for example to count
missed deadlines. Use `wait_throw()` when any fault should abort the loop.

## Statistics

With `EnableStats = true`, `stats()` returns:

| Field      | Content |
|------------|---------|
| `n`        | Number of on-time cycles included in `mean` and `sd` |
| `min`      | Shortest cycle time (`inf` until the second cycle completes) |
| `max`      | Longest cycle time |
| `mean`     | Mean cycle time |
| `sd`       | Sample standard deviation of the cycle time |
| `tet`      | Task execution time of the last cycle |
| `mean_tet` | Mean task execution time |

These rules decide which cycles count:

- The first cycle after `start()` is skipped, because it includes setup time.
- `interrupted` cycles are skipped, because they are not real measurements.
- Late cycles (`max_wait_exceeded`) update `min` and `max`, but
  not `n`, `mean`, `sd` or `mean_tet`. That way `mean` and `sd` describe the
  nominal jitter, while `max` shows the worst case.

## Caveats

- **Ctrl-C.** A `SIGINT` handler interrupts `wait()`, which returns
  `interrupted` (or makes `wait_throw()` throw). Check your `running` flag
  before treating it as an error, as the smoke test does.
- **Thread affinity.** `enable_rt_scheduler()` acts on the calling thread:
  call it from the thread that runs the loop.
- **Spinning costs CPU.** A spin margin keeps one core busy for that margin in
  every cycle; on battery-powered machines keep it small.
- **macOS services.** macOS stretches the timed sleeps of throttled processes
  through timer coalescing: a 50 ms loop can run at 80-140 ms. A process is
  throttled in one of two ways:
  - *Background state* (`setpriority(PRIO_DARWIN_PROCESS, ...)`,
    `taskpolicy -b`): `start()` clears it, so nothing is needed.
  - *QoS clamp*, applied by whoever launches the process (launchd,
    `taskpolicy -c`). The process cannot lift it. `enable_rt_scheduler()`
    gets around a `utility` clamp but not a `background` one.

  For a launchd service, set the job to run without resource limits and
  call `enable_rt_scheduler()` in the loop thread:
  ```xml
  <key>ProcessType</key>
  <string>Interactive</string>
  ```
  Never use `Background` as `ProcessType` for a timed loop.
- **macOS and Windows are not real-time OSes.** Without a spin margin, expect
  jitter of tens to hundreds of microseconds, and occasionally more under
  load.

## Real-time scheduling

`enable_rt_scheduler()` raises the calling thread to the best real-time class
of the OS. Call it before `start()`, from the loop thread:

```cpp
T1mer<std::chrono::microseconds, true> t(1ms, 1100us);
try {
  t.enable_rt_scheduler();
} catch (const T1merError &) {
  t.set_spin_margin(200us); // no RT class available: spin instead
}
t.start();
```

- **Linux**: only on PREEMPT-RT kernels (it throws on any other kernel, where
  `SCHED_FIFO` does not bound latency). It locks memory with `mlockall`,
  prefaults the stack and switches the thread to `SCHED_FIFO` with the given
  priority (1-99, default 80). This needs privileges, so use one of these:
  - run as root (only for testing);
  - grant the capability to the binary: `sudo setcap cap_sys_nice,cap_ipc_lock+ep ./my_app`;
  - raise the limits for your user in `/etc/security/limits.conf`:
    ```
    youruser  -  rtprio   99
    youruser  -  memlock  unlimited
    ```
- **macOS**: applies the Mach time-constraint policy, sized on the interval.
  No root is needed.
- **Windows**: sets `THREAD_PRIORITY_TIME_CRITICAL` and
  `REALTIME_PRIORITY_CLASS`, and opts out of power throttling. The real-time
  class needs Administrator rights; without them Windows silently grants
  `HIGH`, and the call throws.

On Linux, to reduce jitter further, also consider isolating a CPU
(`isolcpus=`, `nohz_full=`) and pinning the loop thread to it, and avoid
allocation, I/O and locks inside the loop.

GitHub-hosted runners do not run PREEMPT-RT kernels, so CI says nothing about
real-time latency: measure it on the target machine with the smoke test.

## Smoke test and performance assessment

`t1mer_smoke` runs a timed loop with a simulated task that takes 20% of the
period. It prints one CSV row per cycle on stdout; diagnostics go to stderr.

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DT1MER_BUILD_SMOKE=ON
cmake --build build
./build/t1mer_smoke [period_s=0.01] [cycles=0] [spin_us=0]   # cycles 0: run until Ctrl-C
```

For example, 1000 cycles at 5 ms:

```bash
./build/t1mer_smoke 0.005 1000 > run.csv
```

The columns are:

| Column   | Content |
|----------|---------|
| `n`      | Cycle index |
| `dt`     | Cycle time of this cycle (s) |
| `min`, `max`, `mean`, `sd` | Running statistics so far (s); see [Statistics](#statistics) |
| `tet`    | Task execution time of this cycle (s) |
| `status` | `0` ok, `1` max_wait_exceeded, `2` interrupted |

`max_wait` is set to 10 times the period, and `spin_us` sets the spin margin
in microseconds. The program tries `enable_rt_scheduler()` and prints a
warning if it fails. A summary is printed on
stderr when the program exits.

To compare machines or kernels, look at the distribution of `dt`: a histogram
of `dt - period` shows the jitter, and the final `max` shows the worst case.
Use the same period and enough cycles: at least 10 000 if you care about the
tail.

## Building and running the tests

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DT1MER_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

The tests use [Catch2 v3](https://github.com/catchorg/Catch2). If Catch2 3.x
is installed (e.g. `brew install catch2`, `apt-get install catch2`), CMake uses
it; otherwise it downloads and builds it with FetchContent. They cover:

- argument validation;
- each `Status` value;
- the statistics;
- restarting a timer;
- the spin margin.

Timing assertions use wide tolerances so that they pass on noisy machines.
The test that checks the mean cycle time against the interval is tagged
`[timing]`; skip it with `./build/t1mer_tests "~[timing]"`.

GitHub Actions ([.github/workflows/ci.yml](.github/workflows/ci.yml)) builds
and tests on every push and pull request, on Ubuntu, macOS and Windows
(MSVC). Each job also runs a short smoke test. Linux and macOS install the
prebuilt Catch2 package; Windows builds it from source and caches the objects
with ccache between runs. The macOS runners are VMs that
stretch timed sleeps, so there the `[timing]` test only raises a warning.

## License

MIT. See [LICENSE](LICENSE).
