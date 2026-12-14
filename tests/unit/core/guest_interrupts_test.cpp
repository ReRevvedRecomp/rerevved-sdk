#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <thread>
#include <vector>

#include <rex/thread/mutex.h>

namespace {

using rex::thread::global_critical_region;
using rex::thread::guest_interrupts;

constexpr auto kBound = std::chrono::seconds(30);

bool RegionFreeForOtherThread() {
  return std::async(std::launch::async,
                    [] {
                      if (!global_critical_region::mutex().try_lock()) {
                        return false;
                      }
                      global_critical_region::mutex().unlock();
                      return true;
                    })
      .get();
}

}  // namespace

TEST_CASE("Nested disable reports disabled until the outermost enable", "[guest_interrupts]") {
  CHECK(guest_interrupts::EnableBit() == 0x8000);
  guest_interrupts::Disable();
  CHECK(guest_interrupts::EnableBit() == 0);
  CHECK_FALSE(RegionFreeForOtherThread());
  guest_interrupts::Disable();
  CHECK(guest_interrupts::EnableBit() == 0);
  guest_interrupts::Enable();
  CHECK(guest_interrupts::EnableBit() == 0);
  CHECK_FALSE(RegionFreeForOtherThread());
  guest_interrupts::Enable();
  CHECK(guest_interrupts::EnableBit() == 0x8000);
  CHECK(RegionFreeForOtherThread());
}

TEST_CASE("Holding the region outside a window still reads enabled", "[guest_interrupts]") {
  // Kernel code takes the region without counting a window, so the guest sees interrupts enabled.
  auto lock = global_critical_region::AcquireDirect();
  CHECK(guest_interrupts::EnableBit() == 0x8000);
}

// Releases a gate and joins on every exit path, so a failed REQUIRE never
// unwinds past a joinable thread.
struct JoinGuard {
  std::thread& thread;
  std::atomic<bool>& gate;
  ~JoinGuard() {
    gate.store(true);
    if (thread.joinable()) {
      thread.join();
    }
  }
};

bool WaitFor(const std::atomic<bool>& flag) {
  const auto deadline = std::chrono::steady_clock::now() + kBound;
  while (!flag.load()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

TEST_CASE("Another thread's window does not disable this thread", "[guest_interrupts]") {
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};
  std::thread holder([&] {
    guest_interrupts::Disable();
    entered.store(true);
    WaitFor(release);
    guest_interrupts::Enable();
  });
  JoinGuard guard{holder, release};
  REQUIRE(WaitFor(entered));

  CHECK(guest_interrupts::EnableBit() == 0x8000);

  release.store(true);
  holder.join();
  CHECK(RegionFreeForOtherThread());
}

TEST_CASE("Windows from many threads keep a plain read-modify-write exact", "[guest_interrupts]") {
  // The counter is deliberately not atomic; only the window orders the threads.
  constexpr int kThreads = 8;
  constexpr int kIterations = 20000;
  uint32_t counter = 0;
  std::atomic<bool> go{false};
  std::atomic<uint32_t> bad_restore{0};

  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&] {
      while (!go.load()) {
        std::this_thread::yield();
      }
      for (int n = 0; n < kIterations; ++n) {
        const uint64_t saved = guest_interrupts::EnableBit();
        guest_interrupts::Disable();
        const uint32_t loaded = counter;
        counter = loaded + 1;
        guest_interrupts::Enable();
        if (saved != 0x8000) {
          bad_restore.fetch_add(1);
        }
      }
    });
  }
  go.store(true);
  for (auto& thread : threads) {
    thread.join();
  }
  CHECK(counter == uint32_t(kThreads) * kIterations);
  CHECK(bad_restore.load() == 0);
}

TEST_CASE("Windows and kernel holders of the region exclude each other", "[guest_interrupts]") {
  constexpr int kThreads = 8;
  constexpr int kIterations = 20000;
  uint32_t counter = 0;
  std::atomic<bool> go{false};

  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&, guest = (i % 2) == 0] {
      while (!go.load()) {
        std::this_thread::yield();
      }
      for (int n = 0; n < kIterations; ++n) {
        if (guest) {
          guest_interrupts::Disable();
          counter = counter + 1;
          guest_interrupts::Enable();
        } else {
          auto lock = global_critical_region::AcquireDirect();
          counter = counter + 1;
        }
      }
    });
  }
  go.store(true);
  for (auto& thread : threads) {
    thread.join();
  }
  CHECK(counter == uint32_t(kThreads) * kIterations);
}
