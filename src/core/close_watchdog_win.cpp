#include <rex/platform.h>

static_assert(REX_PLATFORM_WIN32, "This file is Windows-only");

#include "platform_win.h"

#include <algorithm>
#include <intrin.h>
#include <new>

#include "close_watchdog_internal.h"

namespace rex {

struct CloseWatchdogWake::Impl {
  HANDLE event = nullptr;
};

CloseWatchdogWake::CloseWatchdogWake() noexcept : impl_(new(std::nothrow) Impl) {
  if (impl_) {
    impl_->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  }
}

CloseWatchdogWake::~CloseWatchdogWake() {
  if (impl_) {
    if (impl_->event) {
      CloseHandle(impl_->event);
    }
    delete impl_;
  }
}

bool CloseWatchdogWake::valid() const noexcept {
  return impl_ && impl_->event;
}

bool CloseWatchdogWake::Signal() noexcept {
  return SetEvent(impl_->event) != FALSE;
}

void CloseWatchdogWake::Wait(std::chrono::nanoseconds timeout) noexcept {
  long long millis = (timeout.count() + 999999) / 1000000;
  DWORD ms = static_cast<DWORD>(std::min<long long>(millis, 0x7FFFFFFE));
  WaitForSingleObject(impl_->event, ms);
}

[[noreturn]] void TerminateProcessNow(std::uint32_t exit_code) noexcept {
  // If the OS refuses, fail fast: it bypasses CRT abort handlers, signal handlers and
  // dialogs. Keep retrying in case it ever returns.
  constexpr unsigned kFastFailFatalAppExit = 7;
  for (;;) {
    TerminateProcess(GetCurrentProcess(), exit_code);
    __fastfail(kFastFailFatalAppExit);
  }
}

}  // namespace rex
