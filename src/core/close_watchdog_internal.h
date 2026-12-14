#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>

#include <rex/close_watchdog.h>

namespace rex {

// Platform wake object. Signal() allocates nothing and takes no lock.
class CloseWatchdogWake {
 public:
  CloseWatchdogWake() noexcept;
  ~CloseWatchdogWake();
  CloseWatchdogWake(const CloseWatchdogWake&) = delete;
  CloseWatchdogWake& operator=(const CloseWatchdogWake&) = delete;

  bool valid() const noexcept;
  bool Signal() noexcept;
  void Wait(std::chrono::nanoseconds timeout) noexcept;

 private:
  struct Impl;
  Impl* impl_;
};

using CloseWatchdogTerminateFn = std::function<void(std::uint32_t exit_code)>;
using CloseWatchdogClockFn = std::function<std::chrono::steady_clock::time_point()>;

inline constexpr std::chrono::nanoseconds kCloseWatchdogSlice = std::chrono::seconds(1);

struct CloseWatchdog::State {
  // One word holds the whole state, so arming is a single compare-exchange.
  static constexpr std::int64_t kUnset = std::numeric_limits<std::int64_t>::min();
  static constexpr std::int64_t kStopping = std::numeric_limits<std::int64_t>::max();

  std::atomic<std::int64_t> deadline_ticks{kUnset};
  std::uint32_t exit_code;
  CloseWatchdogTerminateFn terminate;
  CloseWatchdogClockFn clock;
  std::chrono::nanoseconds slice;
  CloseWatchdogWake wake;
  std::thread thread;

  std::mutex start_mutex;
  std::condition_variable start_cv;
  bool started = false;
};

struct CloseWatchdogTestOptions {
  CloseWatchdogTerminateFn terminate = &TerminateProcessNow;
  CloseWatchdogClockFn clock = &std::chrono::steady_clock::now;
  std::chrono::nanoseconds slice = kCloseWatchdogSlice;
};

struct CloseWatchdogInternal {
  static std::unique_ptr<CloseWatchdog> Create(std::uint32_t exit_code,
                                               const CloseWatchdogTestOptions& options) noexcept;
  static bool PublishWithoutSignal(CloseWatchdog& watchdog,
                                   std::chrono::steady_clock::time_point deadline) noexcept;
};

}  // namespace rex
