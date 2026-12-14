#include <rex/platform.h>

static_assert(REX_PLATFORM_LINUX || REX_PLATFORM_MAC, "This file is POSIX-only");

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <limits>
#include <new>

#include "close_watchdog_internal.h"

namespace rex {

// A non-blocking pipe is the wake object: write() allocates nothing and takes no lock,
// and it exists on every POSIX target (unnamed semaphores do not on macOS).
struct CloseWatchdogWake::Impl {
  int read_fd = -1;
  int write_fd = -1;
};

namespace {

bool SetupFd(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    return false;
  }
  return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

}  // namespace

CloseWatchdogWake::CloseWatchdogWake() noexcept : impl_(new(std::nothrow) Impl) {
  if (!impl_) {
    return;
  }
  int fds[2];
  if (pipe(fds) != 0) {
    return;
  }
  if (!SetupFd(fds[0]) || !SetupFd(fds[1])) {
    close(fds[0]);
    close(fds[1]);
    return;
  }
  impl_->read_fd = fds[0];
  impl_->write_fd = fds[1];
}

CloseWatchdogWake::~CloseWatchdogWake() {
  if (impl_) {
    if (impl_->read_fd >= 0) {
      close(impl_->read_fd);
      close(impl_->write_fd);
    }
    delete impl_;
  }
}

bool CloseWatchdogWake::valid() const noexcept {
  return impl_ && impl_->read_fd >= 0;
}

bool CloseWatchdogWake::Signal() noexcept {
  const char byte = 1;
  ssize_t written;
  do {
    written = write(impl_->write_fd, &byte, 1);
  } while (written < 0 && errno == EINTR);
  // A full pipe already holds a pending wake.
  return written == 1 || (written < 0 && errno == EAGAIN);
}

void CloseWatchdogWake::Wait(std::chrono::nanoseconds timeout) noexcept {
  long long millis = (timeout.count() + 999999) / 1000000;
  int ms = static_cast<int>(std::min<long long>(millis, std::numeric_limits<int>::max()));
  pollfd pfd{impl_->read_fd, POLLIN, 0};
  if (poll(&pfd, 1, ms) > 0) {
    // One bounded read: a pipe kept full by repeated signals must not keep the worker from
    // re-reading the clock. Bytes left over only make the next wait return at once.
    char buf[256];
    (void)read(impl_->read_fd, buf, sizeof(buf));
  }
}

[[noreturn]] void TerminateProcessNow(std::uint32_t exit_code) noexcept {
  _exit(static_cast<int>(exit_code));
}

}  // namespace rex
