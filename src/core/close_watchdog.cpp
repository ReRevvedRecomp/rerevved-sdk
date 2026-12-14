#include <rex/close_watchdog.h>

#include <algorithm>
#include <limits>
#include <type_traits>
#include <new>

#include "close_watchdog_internal.h"

namespace rex {

namespace {

using Clock = std::chrono::steady_clock;
static_assert(std::is_same_v<Clock::duration, std::chrono::nanoseconds>,
              "deadline arithmetic assumes nanosecond ticks");

std::int64_t SaturatedSub(std::int64_t a, std::int64_t b) noexcept {
  constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  if (b > 0 && a < kMin + b) {
    return kMin;
  }
  if (b < 0 && a > kMax + b) {
    return kMax;
  }
  return a - b;
}

std::int64_t ClampDeadline(Clock::time_point deadline) noexcept {
  return std::clamp(deadline.time_since_epoch().count(), CloseWatchdog::State::kUnset + 1,
                    CloseWatchdog::State::kStopping - 1);
}

void WatchdogMain(std::shared_ptr<CloseWatchdog::State> state) noexcept {
  using State = CloseWatchdog::State;
  {
    // Notify under the lock: Create returns only after this scope releases it.
    std::lock_guard<std::mutex> lock(state->start_mutex);
    state->started = true;
    state->start_cv.notify_all();
  }
  for (;;) {
    const std::int64_t deadline = state->deadline_ticks.load(std::memory_order_acquire);
    if (deadline == State::kStopping) {
      return;
    }
    if (deadline != State::kUnset) {
      std::int64_t now = state->clock().time_since_epoch().count();
      std::int64_t remaining = SaturatedSub(deadline, now);
      if (remaining <= 0) {
        state->terminate(state->exit_code);
        return;
      }
      // Bounded slices: a sleep/resume or lost wake delays the exit by at most one slice.
      state->wake.Wait(std::min(std::chrono::nanoseconds(remaining), state->slice));
    } else {
      // Same slice bound: a stalled publisher or failed signal delays arming by at most one slice.
      state->wake.Wait(state->slice);
    }
  }
}

}  // namespace

std::unique_ptr<CloseWatchdog> CloseWatchdogInternal::Create(
    std::uint32_t exit_code, const CloseWatchdogTestOptions& options) noexcept {
  try {
    auto state = std::make_shared<CloseWatchdog::State>();
    if (!state->wake.valid()) {
      return nullptr;
    }
    state->exit_code = exit_code;
    state->terminate = options.terminate;
    state->clock = options.clock;
    state->slice = options.slice;
    // Allocate the owner first so a failure here cannot leave a running thread behind.
    std::unique_ptr<CloseWatchdog> owner(new CloseWatchdog(state));
    state->thread = std::thread(WatchdogMain, state);
    std::unique_lock<std::mutex> lock(state->start_mutex);
    state->start_cv.wait(lock, [&] { return state->started; });
    return owner;
  } catch (...) {
    return nullptr;
  }
}

std::unique_ptr<CloseWatchdog> CloseWatchdog::Create(std::uint32_t exit_code) noexcept {
  return CloseWatchdogInternal::Create(exit_code, CloseWatchdogTestOptions{});
}

CloseWatchdog::CloseWatchdog(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}

CloseWatchdog::~CloseWatchdog() {
  std::int64_t expected = State::kUnset;
  if (state_->deadline_ticks.compare_exchange_strong(expected, State::kStopping,
                                                     std::memory_order_acq_rel)) {
    state_->wake.Signal();
    if (state_->thread.joinable()) {
      state_->thread.join();
    }
  } else if (state_->thread.joinable()) {
    state_->thread.detach();
  }
}

bool CloseWatchdog::Arm(Clock::time_point deadline) noexcept {
  std::int64_t expected = State::kUnset;
  const bool won = state_->deadline_ticks.compare_exchange_strong(expected, ClampDeadline(deadline),
                                                                  std::memory_order_acq_rel);
  // Winner and losers both signal: a caller suspended between publishing and signalling is
  // covered by any later caller.
  const bool signalled = state_->wake.Signal();
  return won && signalled;
}

bool CloseWatchdog::armed() const noexcept {
  const std::int64_t deadline = state_->deadline_ticks.load(std::memory_order_acquire);
  return deadline != State::kUnset && deadline != State::kStopping;
}

bool CloseWatchdogInternal::PublishWithoutSignal(CloseWatchdog& watchdog,
                                                 Clock::time_point deadline) noexcept {
  std::int64_t expected = CloseWatchdog::State::kUnset;
  return watchdog.state_->deadline_ticks.compare_exchange_strong(expected, ClampDeadline(deadline),
                                                                 std::memory_order_acq_rel);
}

}  // namespace rex
