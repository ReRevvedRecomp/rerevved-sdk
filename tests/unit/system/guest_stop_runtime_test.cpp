/**
 * Each case runs in its own process (see CMake): the Runtime owns the single guest Memory and a
 * park-stop is irreversible. The Runtime is left alive at exit on purpose, so no teardown races
 * with threads still blocked.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>

#include <catch2/catch_test_macros.hpp>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/guest_stop.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xevent.h>
#include <rex/system/xthread.h>
#include <rex/thread.h>

using namespace rex;
using namespace rex::system;
using std::chrono::steady_clock;

namespace {

constexpr std::chrono::seconds kBound{30};

class Event {
 public:
  void Set() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      set_ = true;
    }
    cv_.notify_all();
  }
  bool WaitFor(std::chrono::milliseconds timeout = kBound) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [this] { return set_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool set_ = false;
};

struct Shared {
  Event entered;
  Event past_wait;
  std::atomic<bool> after_wait{false};
  std::atomic<bool> after_scope{false};
  std::atomic<bool> body_ran{false};
  std::atomic<int> park_result{-1};
  object_ref<XEvent> wait_event;
};
Shared* g = nullptr;

constexpr uint32_t kCodeBase = 0x82000000;
constexpr uint32_t kImageSize = 0x100000;
constexpr uint32_t kBodyBase = kCodeBase + 0x1000;

void SignalAndWaitOnEvent(uint32_t alertable) {
  g->entered.Set();
  g->wait_event->Wait(0, 0, alertable, nullptr);
}

void BodyRecord(PPCContext&, uint8_t*) {
  g->body_ran = true;
}

void BodyWaitOutside(PPCContext&, uint8_t*) {
  SignalAndWaitOnEvent(1);
  g->after_wait = true;
}

void BodyWaitInDeferral(PPCContext&, uint8_t*) {
  {
    GuestStopDeferral scope;
    SignalAndWaitOnEvent(1);
    g->after_wait = true;
  }
  g->after_scope = true;
}

void BodyWaitNonAlertable(PPCContext&, uint8_t*) {
  SignalAndWaitOnEvent(0);
  g->after_wait = true;
  g->past_wait.Set();
}

void BodyParkForStop(PPCContext&, uint8_t*) {
  g->entered.Set();
  XThread::ParkForStop();
  g->after_wait = true;
}

void BodyParkForStopInDeferral(PPCContext&, uint8_t*) {
  {
    GuestStopDeferral scope;
    g->park_result = XThread::ParkForStop() ? 1 : 0;
    SignalAndWaitOnEvent(0);
    g->after_wait = true;
  }
  g->after_scope = true;
}

void BodyExitInDeferral(PPCContext&, uint8_t*) {
  GuestStopDeferral scope;
  SignalAndWaitOnEvent(1);
  XThread::GetCurrentThread()->Exit(0);
}

struct Rig {
  std::unique_ptr<Runtime> runtime;
  KernelState* kernel = nullptr;
};

Rig& GetRig() {
  static Rig* rig = [] {
    rex::InitLogging();
    auto* r = new Rig();
    g = new Shared();
    r->runtime = std::make_unique<Runtime>(std::filesystem::path{});
    REQUIRE(r->runtime->Setup(RuntimeConfig{.tool_mode = true}) == X_STATUS_SUCCESS);
    auto* fd = r->runtime->function_dispatcher();
    REQUIRE(fd->InitializeFunctionTable(kCodeBase, 0x10000, kCodeBase, kImageSize,
                                        /*is_entrypoint=*/true));
    PPCFunc* bodies[] = {
        BodyRecord,           BodyWaitOutside, BodyWaitInDeferral,       BodyExitInDeferral,
        BodyWaitNonAlertable, BodyParkForStop, BodyParkForStopInDeferral};
    for (uint32_t i = 0; i < 7; ++i) {
      REQUIRE(fd->SetFunction(kBodyBase + i * 0x100, bodies[i]));
    }
    r->kernel = r->runtime->kernel_state();
    g->wait_event = object_ref<XEvent>(new XEvent(r->kernel));
    g->wait_event->Initialize(/*manual_reset=*/true, /*initial_state=*/false);
    return r;
  }();
  return *rig;
}

enum Body : uint32_t {
  kRecord = 0,
  kWaitOutside,
  kWaitInDeferral,
  kExitInDeferral,
  kWaitNonAlertable,
  kParkForStop,
  kParkForStopInDeferral,
};

object_ref<XThread> StartThread(Rig& rig, Body body, uint32_t flags = 0) {
  auto thread = object_ref<XThread>(new XThread(rig.kernel, 64 * 1024, 0, kBodyBase + body * 0x100,
                                                0, flags, /*guest_thread=*/true));
  REQUIRE(thread->Create() == X_STATUS_SUCCESS);
  return thread;
}

GuestStopResult Snapshot(Rig& rig) {
  return rig.kernel->ParkGuestThreadsUntil(steady_clock::now());
}
GuestStopResult Wait(Rig& rig) {
  return rig.kernel->ParkGuestThreadsUntil(steady_clock::now() + kBound);
}

}  // namespace

TEST_CASE("a thread is registered before it runs and parks before its body", "[guest_stop_rt]") {
  Rig& rig = GetRig();
  auto thread = StartThread(rig, kRecord, X_CREATE_SUSPENDED);

  auto before = Snapshot(rig);
  CHECK(before.status == GuestStopStatus::kStopped);
  CHECK(before.unstarted_count == 1);
  CHECK(!g->body_ran.load());

  uint32_t previous = 0;
  REQUIRE(thread->Resume(&previous) == X_STATUS_SUCCESS);
  auto after = Wait(rig);
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
  CHECK(after.unstarted_count == 0);
  CHECK(!g->body_ran.load());
}

TEST_CASE("a thread in a kernel wait outside a deferral parks", "[guest_stop_rt]") {
  Rig& rig = GetRig();
  auto thread = StartThread(rig, kWaitOutside);
  REQUIRE(g->entered.WaitFor());

  auto result = Wait(rig);
  CHECK(result.status == GuestStopStatus::kStopped);
  CHECK(result.parked_count + result.blocked_count == 1);
  CHECK(result.stragglers.empty());
  CHECK(!g->after_wait.load());
}

TEST_CASE("a thread in a non-alertable wait is counted stopped", "[guest_stop_rt]") {
  Rig& rig = GetRig();
  auto thread = StartThread(rig, kWaitNonAlertable);
  REQUIRE(g->entered.WaitFor());

  auto result = Wait(rig);
  CHECK(result.status == GuestStopStatus::kStopped);
  CHECK(result.parked_count + result.blocked_count == 1);
  CHECK(result.stragglers.empty());
  CHECK(!g->after_wait.load());

  // Release the wait after the stop: the post-wait check must park the thread before the code
  // after it runs. A bounded wait on a flag only that code sets can only fail by seeing it.
  g->wait_event->Set(0, false);
  CHECK(!g->past_wait.WaitFor(std::chrono::milliseconds(1000)));
  CHECK(!g->after_wait.load());
}

TEST_CASE("ParkForStop parks the calling guest thread", "[guest_stop_rt]") {
  Rig& rig = GetRig();
  auto thread = StartThread(rig, kParkForStop);
  REQUIRE(g->entered.WaitFor());

  auto result = Wait(rig);
  CHECK(result.status == GuestStopStatus::kStopped);
  CHECK(result.parked_count == 1);
  CHECK(result.stragglers.empty());
  CHECK(!g->after_wait.load());
}

TEST_CASE("ParkForStop under a deferral does nothing", "[guest_stop_rt]") {
  Rig& rig = GetRig();
  auto thread = StartThread(rig, kParkForStopInDeferral);
  REQUIRE(g->entered.WaitFor());
  CHECK(g->park_result.load() == 0);
  CHECK(!XThread::ParkForStop());

  auto during = Snapshot(rig);
  CHECK(during.status == GuestStopStatus::kIncomplete);
  CHECK(during.parked_count == 0);

  g->wait_event->Set(0, false);
  auto after = Wait(rig);
  CHECK(g->after_wait.load());
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
  CHECK(!g->after_scope.load());
}

TEST_CASE("a wait under a deferral completes and the thread parks at scope end",
          "[guest_stop_rt]") {
  Rig& rig = GetRig();
  auto thread = StartThread(rig, kWaitInDeferral);
  REQUIRE(g->entered.WaitFor());

  auto during = Snapshot(rig);
  CHECK(during.status == GuestStopStatus::kIncomplete);
  REQUIRE(during.stragglers.size() == 1);
  CHECK(during.stragglers[0].in_deferral);
  CHECK(!g->after_wait.load());

  g->wait_event->Set(0, false);
  auto after = Wait(rig);
  CHECK(g->after_wait.load());
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
  CHECK(!g->after_scope.load());
}

TEST_CASE("ExTerminateThread under a deferral is not a clean stop", "[guest_stop_rt]") {
  Rig& rig = GetRig();
  auto thread = StartThread(rig, kExitInDeferral);
  REQUIRE(g->entered.WaitFor());

  auto during = Snapshot(rig);
  CHECK(during.status == GuestStopStatus::kIncomplete);

  g->wait_event->Set(0, false);
  auto after = Wait(rig);
  CHECK(after.status == GuestStopStatus::kIncomplete);
  CHECK(after.exited_in_deferral_count == 1);
  CHECK(after.exited_count == 1);
  CHECK(after.stragglers.empty());
}

TEST_CASE("TerminateTitle still exits guest threads when no stop was requested",
          "[guest_stop_rt]") {
  Rig& rig = GetRig();
  auto thread = StartThread(rig, kWaitOutside);
  REQUIRE(g->entered.WaitFor());

  rig.kernel->TerminateTitle();

  REQUIRE(rex::thread::Wait(thread->thread(), false, kBound) == rex::thread::WaitResult::kSuccess);
  CHECK(!thread->is_running());
  CHECK(!g->after_wait.load());
}
