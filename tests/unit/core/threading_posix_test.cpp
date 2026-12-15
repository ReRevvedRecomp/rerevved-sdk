#include <array>
#include <chrono>
#include <ctime>
#include <iterator>
#include <memory>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include <rex/thread.h>

namespace rex::thread {
namespace {

using namespace std::chrono_literals;

#if REX_PLATFORM_LINUX
std::chrono::nanoseconds ThreadCpuTime() {
  timespec ts{};
  REQUIRE(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0);
  return std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec);
}

TEST_CASE("An idle alertable audio wait sleeps between callback checks") {
  std::array<std::unique_ptr<Semaphore>, 8> clients;
  WaitHandle* handles[9];
  for (size_t i = 0; i < clients.size(); ++i) {
    clients[i] = Semaphore::Create(0, 8);
    handles[i] = clients[i].get();
  }
  auto shutdown = Event::CreateAutoResetEvent(false);
  handles[clients.size()] = shutdown.get();

  constexpr auto timeout = 100ms;
  const auto start = std::chrono::steady_clock::now();
  const auto cpu = ThreadCpuTime();
  const auto result = WaitAny(handles, std::size(handles), true, timeout);
  const auto used = ThreadCpuTime() - cpu;
  REQUIRE(result.first == WaitResult::kTimeout);
  CHECK(std::chrono::steady_clock::now() - start >= timeout);
  // A spinning waiter spends nearly the whole timeout on CPU. Exclude other threads.
  CHECK(used < timeout / 2);
}
#endif

TEST_CASE("Alertable WaitAny drains a batch before the auto-reset shutdown event") {
  auto client = Semaphore::Create(0, 2);
  auto shutdown = Event::CreateAutoResetEvent(false);
  WaitHandle* handles[] = {client.get(), shutdown.get()};
  std::thread producer([&] {
    client->Release(2, nullptr);
    shutdown->Set();
  });
  auto first = WaitAny(handles, std::size(handles), true, 1s);
  producer.join();
  REQUIRE(first.first == WaitResult::kSuccess);
  CHECK(first.second == 0);
  auto second = WaitAny(handles, std::size(handles), true, 1s);
  REQUIRE(second.first == WaitResult::kSuccess);
  CHECK(second.second == 0);
  auto stop = WaitAny(handles, std::size(handles), true, 1s);
  REQUIRE(stop.first == WaitResult::kSuccess);
  CHECK(stop.second == 1);
  CHECK(WaitAny(handles, std::size(handles), false, 0ms).first == WaitResult::kTimeout);
}

TEST_CASE("An alertable callback leaves a pending permit for WaitAll") {
  auto client = Semaphore::Create(1, 1);
  auto event = Event::CreateAutoResetEvent(false);
  WaitHandle* handles[] = {client.get(), event.get()};
  bool called = false;
  Thread::GetCurrentThread()->QueueUserCallback([&] { called = true; });
  REQUIRE(WaitAny(handles, std::size(handles), true, 1s).first == WaitResult::kUserCallback);
  REQUIRE(called);
  REQUIRE(WaitAll(handles, std::size(handles), true, 2ms) == WaitResult::kTimeout);
  event->Set();
  REQUIRE(WaitAll(handles, std::size(handles), true, 1s) == WaitResult::kSuccess);
  CHECK(WaitAny(handles, std::size(handles), false, 0ms).first == WaitResult::kTimeout);
}

TEST_CASE("SignalAndWait signals once and waits through callback polling intervals") {
  auto sent = Semaphore::Create(0, 2);
  auto reply = Event::CreateAutoResetEvent(false);
  CHECK(SignalAndWait(sent.get(), reply.get(), true, 5ms) == WaitResult::kTimeout);
  REQUIRE(Wait(sent.get(), false, 0ms) == WaitResult::kSuccess);
  CHECK(Wait(sent.get(), false, 0ms) == WaitResult::kTimeout);

  reply->Set();
  CHECK(Wait(reply.get(), true) == WaitResult::kSuccess);
}

}  // namespace
}  // namespace rex::thread
