#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <rex/close_watchdog.h>

#include "core/close_watchdog_internal.h"

namespace {

using Clock = std::chrono::steady_clock;
using Ns = std::chrono::nanoseconds;

constexpr auto kBound = std::chrono::seconds(30);

// Per-test state shared with the watchdog worker by shared_ptr, so a late or detached worker
// only touches its own state, never another test's.
struct Fixture {
  std::mutex mutex;
  std::condition_variable cv;
  int calls = 0;
  std::uint32_t code = 0;
  std::int64_t fake_ticks = 0;
  std::uint64_t clock_reads = 0;

  void Record(std::uint32_t exit_code) {
    std::lock_guard<std::mutex> lock(mutex);
    ++calls;
    code = exit_code;
    cv.notify_all();
  }

  // Only the worker reads the clock, so counting reads lets a test wait for re-checks.
  Clock::time_point Now() {
    std::lock_guard<std::mutex> lock(mutex);
    ++clock_reads;
    cv.notify_all();
    return Clock::time_point(Ns(fake_ticks));
  }

  void SetNow(Clock::time_point t) {
    std::lock_guard<std::mutex> lock(mutex);
    fake_ticks = t.time_since_epoch().count();
  }

  bool WaitForCall() {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, kBound, [&] { return calls > 0; });
  }

  bool WaitForChecks(std::uint64_t count) {
    std::unique_lock<std::mutex> lock(mutex);
    const std::uint64_t target = clock_reads + count;
    return cv.wait_for(lock, kBound, [&] { return clock_reads >= target; });
  }

  int Calls() {
    std::lock_guard<std::mutex> lock(mutex);
    return calls;
  }
  std::uint32_t Code() {
    std::lock_guard<std::mutex> lock(mutex);
    return code;
  }
};

std::unique_ptr<rex::CloseWatchdog> MakeFake(const std::shared_ptr<Fixture>& fx,
                                             std::uint32_t exit_code = 1,
                                             Ns slice = std::chrono::milliseconds(1)) {
  rex::CloseWatchdogTestOptions options;
  options.terminate = [fx](std::uint32_t code) { fx->Record(code); };
  options.clock = [fx] { return fx->Now(); };
  options.slice = slice;
  return rex::CloseWatchdogInternal::Create(exit_code, options);
}

// Destroys on a helper thread so a hang fails after a bounded wait instead of blocking.
bool DestroyBounded(std::unique_ptr<rex::CloseWatchdog> watchdog) {
  auto done = std::make_shared<std::promise<void>>();
  auto finished = done->get_future();
  std::shared_ptr<rex::CloseWatchdog> owned(std::move(watchdog));
  std::thread destroyer([owned = std::move(owned), done]() mutable {
    owned.reset();
    done->set_value();
  });
  if (finished.wait_for(kBound) != std::future_status::ready) {
    destroyer.detach();
    return false;
  }
  destroyer.join();
  return true;
}

constexpr auto kStart = Clock::time_point(std::chrono::hours(100));

}  // namespace

TEST_CASE("CloseWatchdog is not fired before the deadline and fires at it", "[close_watchdog]") {
  auto fx = std::make_shared<Fixture>();
  fx->SetNow(kStart);
  auto watchdog = MakeFake(fx, 7);
  REQUIRE(watchdog);
  CHECK_FALSE(watchdog->armed());

  const auto deadline = kStart + std::chrono::seconds(10);
  REQUIRE(watchdog->Arm(deadline));
  CHECK(watchdog->armed());

  REQUIRE(fx->WaitForChecks(3));
  CHECK(fx->Calls() == 0);

  fx->SetNow(deadline - Ns(1));
  REQUIRE(fx->WaitForChecks(3));
  CHECK(fx->Calls() == 0);

  fx->SetNow(deadline);
  REQUIRE(fx->WaitForCall());
  CHECK(fx->Calls() == 1);
  CHECK(fx->Code() == 7);
}

TEST_CASE("CloseWatchdog re-checks the clock after a jump past the deadline", "[close_watchdog]") {
  auto fx = std::make_shared<Fixture>();
  fx->SetNow(kStart);
  auto watchdog = MakeFake(fx);
  REQUIRE(watchdog);
  REQUIRE(watchdog->Arm(kStart + std::chrono::hours(1)));
  REQUIRE(fx->WaitForChecks(2));
  CHECK(fx->Calls() == 0);

  fx->SetNow(kStart + std::chrono::hours(2));
  REQUIRE(fx->WaitForCall());
  CHECK(fx->Calls() == 1);
}

TEST_CASE("CloseWatchdog treats a deadline already past as immediate", "[close_watchdog]") {
  auto fx = std::make_shared<Fixture>();
  fx->SetNow(kStart);
  auto watchdog = MakeFake(fx, 3);
  REQUIRE(watchdog);
  CHECK(watchdog->Arm(Clock::time_point(std::chrono::hours(1))));
  REQUIRE(fx->WaitForCall());
  CHECK(fx->Calls() == 1);
  CHECK(fx->Code() == 3);
}

TEST_CASE("CloseWatchdog second Arm cannot move the deadline", "[close_watchdog]") {
  auto fx = std::make_shared<Fixture>();
  fx->SetNow(kStart);
  auto watchdog = MakeFake(fx);
  REQUIRE(watchdog);
  const auto deadline = kStart + std::chrono::seconds(10);
  REQUIRE(watchdog->Arm(deadline));
  CHECK_FALSE(watchdog->Arm(deadline + std::chrono::hours(1)));
  CHECK_FALSE(watchdog->Arm(kStart));

  REQUIRE(fx->WaitForChecks(3));
  CHECK(fx->Calls() == 0);

  fx->SetNow(deadline);
  REQUIRE(fx->WaitForCall());
  CHECK(fx->Calls() == 1);
}

TEST_CASE("CloseWatchdog handles extreme deadlines without overflow", "[close_watchdog]") {
  auto fx = std::make_shared<Fixture>();
  SECTION("minimum time point fires at once") {
    fx->SetNow(kStart);
    auto watchdog = MakeFake(fx);
    REQUIRE(watchdog);
    REQUIRE(watchdog->Arm(Clock::time_point::min()));
    REQUIRE(fx->WaitForCall());
  }
  SECTION("maximum time point waits in slices") {
    fx->SetNow(kStart);
    auto watchdog = MakeFake(fx);
    REQUIRE(watchdog);
    REQUIRE(watchdog->Arm(Clock::time_point::max()));
    REQUIRE(fx->WaitForChecks(3));
    CHECK(fx->Calls() == 0);
    fx->SetNow(Clock::time_point::max());
    REQUIRE(fx->WaitForCall());
  }
  SECTION("clock at the minimum against a far deadline does not wrap") {
    fx->SetNow(Clock::time_point::min());
    auto watchdog = MakeFake(fx);
    REQUIRE(watchdog);
    REQUIRE(watchdog->Arm(Clock::time_point::max()));
    REQUIRE(fx->WaitForChecks(3));
    CHECK(fx->Calls() == 0);
    fx->SetNow(Clock::time_point::max());
    REQUIRE(fx->WaitForCall());
  }
}

TEST_CASE("CloseWatchdog destroying an armed instance does not cancel it", "[close_watchdog]") {
  auto fx = std::make_shared<Fixture>();
  fx->SetNow(kStart);
  auto watchdog = MakeFake(fx);
  REQUIRE(watchdog);
  const auto deadline = kStart + std::chrono::seconds(10);
  REQUIRE(watchdog->Arm(deadline));
  REQUIRE(DestroyBounded(std::move(watchdog)));
  fx->SetNow(deadline);
  REQUIRE(fx->WaitForCall());
  CHECK(fx->Calls() == 1);
}

TEST_CASE("CloseWatchdog destroying an un-armed instance stops cleanly", "[close_watchdog]") {
  auto fx = std::make_shared<Fixture>();
  fx->SetNow(kStart);
  auto watchdog = MakeFake(fx);
  REQUIRE(watchdog);
  CHECK_FALSE(watchdog->armed());
  REQUIRE(DestroyBounded(std::move(watchdog)));
  CHECK(fx->Calls() == 0);
}

TEST_CASE("CloseWatchdog concurrent Arm has exactly one winner", "[close_watchdog]") {
  auto fx = std::make_shared<Fixture>();
  fx->SetNow(kStart);
  auto watchdog = MakeFake(fx);
  REQUIRE(watchdog);

  constexpr int kThreads = 8;
  std::mutex mutex;
  std::condition_variable cv;
  bool go = false;
  std::atomic<int> winners{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&] {
      {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [&] { return go; });
      }
      if (watchdog->Arm(Clock::time_point(std::chrono::hours(1)))) {
        ++winners;
      }
    });
  }
  {
    std::lock_guard<std::mutex> lock(mutex);
    go = true;
  }
  cv.notify_all();
  for (auto& t : threads) {
    t.join();
  }
  CHECK(winners.load() == 1);
  REQUIRE(fx->WaitForCall());
  CHECK(fx->Calls() == 1);
}

TEST_CASE("CloseWatchdog public Create yields an un-armed watchdog", "[close_watchdog]") {
  // Never armed here: arming would end the test process.
  auto watchdog = rex::CloseWatchdog::Create(1);
  REQUIRE(watchdog);
  CHECK_FALSE(watchdog->armed());
  REQUIRE(DestroyBounded(std::move(watchdog)));
}

TEST_CASE("CloseWatchdog second caller wakes a worker the winner never signalled",
          "[close_watchdog]") {
  auto fx = std::make_shared<Fixture>();
  fx->SetNow(kStart);
  // An hour-long slice: only a signal, not the slice, can end an idle wait in time.
  auto watchdog = MakeFake(fx, 5, std::chrono::hours(1));
  REQUIRE(watchdog);

  REQUIRE(rex::CloseWatchdogInternal::PublishWithoutSignal(*watchdog, kStart));
  CHECK(watchdog->armed());

  CHECK_FALSE(watchdog->Arm(kStart + std::chrono::hours(1)));
  REQUIRE(fx->WaitForCall());
  CHECK(fx->Calls() == 1);
  CHECK(fx->Code() == 5);
}

TEST_CASE("CloseWatchdog idle worker notices a deadline published without any signal",
          "[close_watchdog]") {
  auto fx = std::make_shared<Fixture>();
  fx->SetNow(kStart);
  auto watchdog = MakeFake(fx, 6);
  REQUIRE(watchdog);

  REQUIRE(rex::CloseWatchdogInternal::PublishWithoutSignal(*watchdog, kStart));
  REQUIRE(fx->WaitForCall());
  CHECK(fx->Code() == 6);
}
