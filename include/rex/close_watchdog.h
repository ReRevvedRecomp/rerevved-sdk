#pragma once

#include <chrono>
#include <cstdint>
#include <memory>

namespace rex {

// Ends the process by an absolute deadline, even if the UI thread, a plugin, the logger or a
// guest thread is blocked. Create() allocates everything the thread needs; Arm() then allocates,
// locks and logs nothing and is safe from any thread. There is no cancel.
class CloseWatchdog {
 public:
  // Null when the thread or its resources cannot be created. Do not call from DllMain or a DLL
  // static initializer: the worker cannot start under the loader lock. Keep `exit_code` within
  // 0-255 for portability.
  static std::unique_ptr<CloseWatchdog> Create(std::uint32_t exit_code) noexcept;

  // Must not run concurrently with Arm. Destroying an armed watchdog does not cancel it: the thread
  // is detached and still ends the process, so its library must stay loaded until exit.
  ~CloseWatchdog();

  CloseWatchdog(const CloseWatchdog&) = delete;
  CloseWatchdog& operator=(const CloseWatchdog&) = delete;

  // One-shot: the first call sets the deadline and later calls return false and change nothing,
  // but every call wakes the thread. Returns true only for the call that set the deadline and woke
  // the thread. A deadline already past ends the process as soon as the thread runs.
  bool Arm(std::chrono::steady_clock::time_point deadline) noexcept;

  bool armed() const noexcept;

  struct State;

 private:
  friend struct CloseWatchdogInternal;
  explicit CloseWatchdog(std::shared_ptr<State> state) noexcept;

  std::shared_ptr<State> state_;
};

// Ends the process now without DLL detach, atexit handlers, static destructors or log flushes;
// flush any output that matters first.
[[noreturn]] void TerminateProcessNow(std::uint32_t exit_code) noexcept;

}  // namespace rex
