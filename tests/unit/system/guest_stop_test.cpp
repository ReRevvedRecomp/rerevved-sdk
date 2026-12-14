/**
 * Unit tests for the park-or-exit stop protocol. Threads are plain std::threads whose registry
 * block hook is replaced so parked threads can be released and joined. Declare shared state
 * before the Harness, which releases and joins workers before that state is destroyed.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/system/guest_stop.h>

using namespace rex::system;

namespace {

using std::chrono::steady_clock;

constexpr std::chrono::seconds kBound{20};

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
  bool WaitUntil(steady_clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_until(lock, deadline, [this] { return set_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool set_ = false;
};

struct Worker {
  std::shared_ptr<GuestStopEntry> entry;
  std::shared_ptr<Event> gone;
};

struct Harness {
  Event release_parked;
  std::mutex parked_mutex;
  std::condition_variable parked_cv;
  int parked_blocks = 0;
  std::unique_ptr<GuestStopRegistry> owner{new GuestStopRegistry([this] {
    {
      std::lock_guard<std::mutex> lock(parked_mutex);
      ++parked_blocks;
    }
    parked_cv.notify_all();
    release_parked.WaitFor();
  })};
  GuestStopRegistry& registry = *owner;
  std::vector<std::thread> threads;
  uint32_t next_id = 1;

  ~Harness() {
    release_parked.Set();
    for (auto& thread : threads) {
      if (thread.joinable()) {
        thread.join();
      }
    }
  }

  // Runs the body on a new thread only after `gate` is set, modelling a suspended thread. With
  // auto_exit the thread publishes its exit and becomes gone when the body ends; otherwise the
  // body does both.
  std::shared_ptr<GuestStopEntry> Spawn(std::function<void(Worker&)> body, Event* gate = nullptr,
                                        GuestStopEntry::WakeFn wake = nullptr,
                                        bool auto_exit = true) {
    Worker worker{registry.Register(next_id++), std::make_shared<Event>()};
    worker.entry->SetDormant(gate != nullptr);
    auto gone = worker.gone;
    worker.entry->SetNativeHooks(std::move(wake), [gone](steady_clock::time_point deadline) {
      return gone->WaitUntil(deadline);
    });
    auto entry = worker.entry;
    threads.emplace_back([this, worker, body = std::move(body), gate, auto_exit]() mutable {
      if (gate) {
        gate->WaitFor();
      }
      registry.BeginExecution(worker.entry);
      body(worker);
      if (auto_exit) {
        registry.MarkExiting(worker.entry);
        worker.gone->Set();
      }
    });
    return entry;
  }

  static void Resume(GuestStopEntry& entry, Event& gate) {
    entry.SetDormant(false);
    gate.Set();
  }

  bool WaitForParkedBlocks(int count) {
    std::unique_lock<std::mutex> lock(parked_mutex);
    return parked_cv.wait_for(lock, kBound, [&] { return parked_blocks >= count; });
  }

  GuestStopResult Snapshot() { return registry.RequestStopAndWait(steady_clock::now()); }
  GuestStopResult Wait() { return registry.RequestStopAndWait(steady_clock::now() + kBound); }
};

}  // namespace

TEST_CASE("nested deferral parks only when the outermost scope ends", "[guest_stop]") {
  Event in_both, leave_inner, left_inner, leave_outer;
  std::atomic<bool> ran_after_inner{false};
  std::atomic<bool> ran_after_outer{false};
  Harness h;

  h.Spawn([&](Worker&) {
    {
      GuestStopDeferral outer;
      {
        GuestStopDeferral inner;
        in_both.Set();
        leave_inner.WaitFor();
      }
      ran_after_inner = true;
      left_inner.Set();
      leave_outer.WaitFor();
    }
    ran_after_outer = true;
  });

  REQUIRE(in_both.WaitFor());
  auto first = h.Snapshot();
  CHECK(first.status == GuestStopStatus::kIncomplete);
  REQUIRE(first.stragglers.size() == 1);
  CHECK(first.stragglers[0].in_deferral);

  leave_inner.Set();
  REQUIRE(left_inner.WaitFor());
  auto between = h.Snapshot();
  CHECK(ran_after_inner.load());
  CHECK(between.status == GuestStopStatus::kIncomplete);
  REQUIRE(between.stragglers.size() == 1);
  CHECK(between.stragglers[0].in_deferral);

  leave_outer.Set();
  auto after = h.Wait();
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
  CHECK(after.exited_count == 0);
  CHECK(!ran_after_outer.load());
}

TEST_CASE("a wait under a deferral completes normally then parks at scope end", "[guest_stop]") {
  Event entered, wait_event;
  std::atomic<int> wake_calls{0};
  std::atomic<bool> wait_completed{false};
  std::atomic<bool> ran_after_scope{false};
  Harness h;

  h.Spawn(
      [&](Worker&) {
        {
          GuestStopDeferral scope;
          entered.Set();
          GuestStopRegistry::ParkIfStopping();
          wait_completed = wait_event.WaitFor();
          GuestStopRegistry::ParkIfStopping();
        }
        ran_after_scope = true;
      },
      nullptr, [&] { wake_calls.fetch_add(1); });

  REQUIRE(entered.WaitFor());
  auto during = h.Snapshot();
  CHECK(during.status == GuestStopStatus::kIncomplete);
  REQUIRE(during.stragglers.size() == 1);
  CHECK(during.stragglers[0].in_deferral);
  CHECK(wake_calls.load() == 0);

  wait_event.Set();
  auto after = h.Wait();
  CHECK(wait_completed.load());
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
  CHECK(!ran_after_scope.load());
}

TEST_CASE("a thread blocked in a wait outside a deferral is woken and parks", "[guest_stop]") {
  Event blocked, wait_event;
  std::atomic<bool> ran_after_wait{false};
  Harness h;

  h.Spawn(
      [&](Worker&) {
        blocked.Set();
        wait_event.WaitFor();
        GuestStopRegistry::ParkIfStopping();
        ran_after_wait = true;
      },
      nullptr, [&] { wait_event.Set(); });

  REQUIRE(blocked.WaitFor());
  auto result = h.Wait();
  CHECK(result.status == GuestStopStatus::kStopped);
  CHECK(result.parked_count == 1);
  CHECK(result.stragglers.empty());
  CHECK(!ran_after_wait.load());
}

TEST_CASE("unstarted and just-created threads park before running a body", "[guest_stop]") {
  Event start_gate, late_gate;
  std::atomic<int> bodies_run{0};
  Harness h;

  auto first = h.Spawn([&](Worker&) { bodies_run.fetch_add(1); }, &start_gate);

  auto before = h.Snapshot();
  CHECK(before.status == GuestStopStatus::kStopped);
  CHECK(before.unstarted_count == 1);
  CHECK(before.parked_count == 0);

  auto second = h.Spawn([&](Worker&) { bodies_run.fetch_add(1); }, &late_gate);
  auto late = h.Snapshot();
  CHECK(late.created_after_stop_count == 1);
  CHECK(late.unstarted_count == 2);
  CHECK(late.status == GuestStopStatus::kStopped);

  Harness::Resume(*first, start_gate);
  Harness::Resume(*second, late_gate);
  REQUIRE(h.WaitForParkedBlocks(2));
  auto after = h.Wait();
  CHECK(after.parked_count == 2);
  CHECK(after.unstarted_count == 0);
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(bodies_run.load() == 0);
}

TEST_CASE("a thread that is starting is waited for until it parks", "[guest_stop]") {
  Event gate;
  std::atomic<int> bodies_run{0};
  Harness h;

  auto entry = h.Spawn([&](Worker&) { bodies_run.fetch_add(1); }, &gate);
  entry->SetDormant(false);

  auto during = h.Snapshot();
  CHECK(during.status == GuestStopStatus::kIncomplete);
  CHECK(during.unstarted_count == 0);
  REQUIRE(during.stragglers.size() == 1);

  gate.Set();
  auto after = h.Wait();
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
  CHECK(bodies_run.load() == 0);
}

TEST_CASE("a scope released on another thread leaves the first thread deferred", "[guest_stop]") {
  Event made, released, finish;
  std::atomic<GuestStopDeferral*> scope{nullptr};
  std::atomic<bool> other_ran_on{false};
  Harness h;

  h.Spawn([&](Worker&) {
    scope = new GuestStopDeferral;
    made.Set();
    finish.WaitFor();
  });
  REQUIRE(made.WaitFor());
  h.Spawn([&](Worker&) {
    delete scope.load();
    other_ran_on = true;
    released.Set();
  });
  REQUIRE(released.WaitFor());
  CHECK(other_ran_on.load());

  auto result = h.Snapshot();
  CHECK(result.status == GuestStopStatus::kIncomplete);
  bool deferred_straggler = false;
  for (const auto& straggler : result.stragglers) {
    deferred_straggler = deferred_straggler || straggler.in_deferral;
  }
  CHECK(deferred_straggler);
  finish.Set();
}

TEST_CASE("a second concurrent host caller does not wait past its deadline", "[guest_stop]") {
  Event started, woken, proceed;
  std::atomic<GuestStopStatus> first_status{GuestStopStatus::kUnknown};
  Harness h;

  h.Spawn(
      [&](Worker&) {
        started.Set();
        proceed.WaitFor();
      },
      nullptr, [&] { woken.Set(); });
  REQUIRE(started.WaitFor());

  std::thread first([&] { first_status = h.Wait().status; });
  struct Joiner {
    std::thread& thread;
    ~Joiner() {
      if (thread.joinable()) {
        thread.join();
      }
    }
  } join_first{first};
  REQUIRE(woken.WaitFor());
  auto second = h.Snapshot();
  CHECK(second.status == GuestStopStatus::kUnknown);

  proceed.Set();
  first.join();
  CHECK(first_status.load() == GuestStopStatus::kStopped);
}

TEST_CASE("an entry for a thread that never ran can be retired", "[guest_stop]") {
  GuestStopRegistry registry;
  auto entry = registry.Register(7);
  entry->SetDormant(true);
  CHECK(registry.RequestStopAndWait(steady_clock::now()).unstarted_count == 1);
  registry.Retire(entry);
  CHECK(registry.RequestStopAndWait(steady_clock::now()).unstarted_count == 0);
}

TEST_CASE("explicit exit while holding a deferral is not a clean stop", "[guest_stop]") {
  Event entered, proceed;
  Harness h;

  h.Spawn([&](Worker&) {
    // Models ExitThread: the scope's destructor never runs.
    alignas(GuestStopDeferral) std::byte storage[sizeof(GuestStopDeferral)];
    new (storage) GuestStopDeferral();
    entered.Set();
    proceed.WaitFor();
  });

  REQUIRE(entered.WaitFor());
  h.Snapshot();
  proceed.Set();
  auto result = h.Wait();
  CHECK(result.status == GuestStopStatus::kIncomplete);
  CHECK(result.exited_in_deferral_count == 1);
  CHECK(result.exited_count == 1);
  CHECK(result.stragglers.empty());
}

TEST_CASE("exit outside a deferral after the request counts as stopped", "[guest_stop]") {
  Event started, proceed;
  Harness h;

  h.Spawn([&](Worker&) {
    started.Set();
    proceed.WaitFor();
  });

  REQUIRE(started.WaitFor());
  h.Snapshot();
  proceed.Set();
  auto result = h.Wait();
  CHECK(result.status == GuestStopStatus::kStopped);
  CHECK(result.exited_count == 1);
  CHECK(result.exited_in_deferral_count == 0);
}

TEST_CASE("a thread that published its exit but is not gone is a straggler", "[guest_stop]") {
  Event exiting_published, release_exit;
  Harness h;

  h.Spawn(
      [&](Worker& w) {
        h.registry.MarkExiting(w.entry);
        exiting_published.Set();
        release_exit.WaitFor();
        w.gone->Set();
      },
      nullptr, nullptr, /*auto_exit=*/false);

  REQUIRE(exiting_published.WaitFor());
  auto during = h.Snapshot();
  CHECK(during.status == GuestStopStatus::kIncomplete);
  REQUIRE(during.stragglers.size() == 1);
  CHECK(during.stragglers[0].exiting);
  CHECK(during.exited_count == 0);

  release_exit.Set();
  auto after = h.Wait();
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.exited_count == 0);
  CHECK(after.stragglers.empty());
}

TEST_CASE("an exit begun inside a deferral before the request is not clean until gone",
          "[guest_stop]") {
  Event exiting_published, release_exit;
  Harness h;

  h.Spawn(
      [&](Worker& w) {
        alignas(GuestStopDeferral) std::byte storage[sizeof(GuestStopDeferral)];
        new (storage) GuestStopDeferral();
        h.registry.MarkExiting(w.entry);
        exiting_published.Set();
        release_exit.WaitFor();
        w.gone->Set();
      },
      nullptr, nullptr, /*auto_exit=*/false);

  REQUIRE(exiting_published.WaitFor());
  auto during = h.Snapshot();
  CHECK(during.status == GuestStopStatus::kIncomplete);
  REQUIRE(during.stragglers.size() == 1);
  CHECK(during.stragglers[0].exiting);
  CHECK(during.stragglers[0].in_deferral);

  release_exit.Set();
  auto after = h.Wait();
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.exited_in_deferral_count == 0);
}

TEST_CASE("a thread that is exiting does not park while its scopes unwind", "[guest_stop]") {
  Event exiting_published, release_exit, scope_left;
  Harness h;

  h.Spawn(
      [&](Worker& w) {
        {
          GuestStopDeferral scope;
          h.registry.MarkExiting(w.entry);
          exiting_published.Set();
          release_exit.WaitFor();
        }
        scope_left.Set();
        w.gone->Set();
      },
      nullptr, nullptr, /*auto_exit=*/false);

  REQUIRE(exiting_published.WaitFor());
  h.Snapshot();
  release_exit.Set();
  REQUIRE(scope_left.WaitFor());
  auto result = h.Wait();
  CHECK(result.parked_count == 0);
  CHECK(h.parked_blocks == 0);
  CHECK(result.stragglers.empty());
}

TEST_CASE("a deferral can end after the registry was destroyed", "[guest_stop]") {
  Event entered, leave;
  Harness h;

  h.Spawn(
      [&](Worker&) {
        GuestStopDeferral scope;
        entered.Set();
        leave.WaitFor();
      },
      nullptr, nullptr, /*auto_exit=*/false);

  REQUIRE(entered.WaitFor());
  h.Snapshot();
  h.owner.reset();
  leave.Set();
  REQUIRE(h.WaitForParkedBlocks(1));
}

TEST_CASE("deadline expiry reports the straggler by id and name", "[guest_stop]") {
  Event started, proceed;
  Harness h;

  auto entry = h.Spawn([&](Worker& w) {
    w.entry->SetName("worker (00000042)");
    started.Set();
    proceed.WaitFor();
    GuestStopRegistry::ParkIfStopping();
  });

  REQUIRE(started.WaitFor());
  auto result = h.Snapshot();
  CHECK(result.status == GuestStopStatus::kIncomplete);
  REQUIRE(result.stragglers.size() == 1);
  CHECK(result.stragglers[0].thread_id == entry->thread_id());
  CHECK(result.stragglers[0].name_known);
  CHECK(result.stragglers[0].name == "worker (00000042)");
  CHECK(!result.stragglers[0].in_deferral);

  proceed.Set();
  auto final_result = h.Wait();
  CHECK(final_result.status == GuestStopStatus::kStopped);
  CHECK(final_result.parked_count == 1);
}

TEST_CASE("a straggler without a name is reported with the name unknown", "[guest_stop]") {
  Event started, proceed;
  Harness h;

  h.Spawn([&](Worker&) {
    started.Set();
    proceed.WaitFor();
  });

  REQUIRE(started.WaitFor());
  auto result = h.Snapshot();
  REQUIRE(result.stragglers.size() == 1);
  CHECK(!result.stragglers[0].name_known);
  CHECK(result.stragglers[0].name.empty());
  proceed.Set();
  h.Wait();
}

TEST_CASE("a guest thread cannot request the stop and non-guest threads are unaffected",
          "[guest_stop]") {
  Event done;
  std::atomic<GuestStopStatus> from_guest{GuestStopStatus::kStopped};
  std::atomic<bool> host_is_guest{true};
  Harness h;

  h.Spawn([&](Worker&) {
    from_guest = h.registry.RequestStopAndWait(steady_clock::now()).status;
    done.Set();
  });
  REQUIRE(done.WaitFor());
  CHECK(from_guest.load() == GuestStopStatus::kUnknown);

  h.Wait();
  std::thread host([&] {
    host_is_guest = GuestStopRegistry::IsGuestThread();
    { GuestStopDeferral scope; }
    GuestStopRegistry::ParkIfStopping();
  });
  host.join();
  CHECK(!host_is_guest.load());
}

TEST_CASE("a thread blocked outside a deferral is counted stopped without waiting out the deadline",
          "[guest_stop]") {
  Event blocked, wait_event;
  std::atomic<bool> ran_after_wait{false};
  Harness h;

  h.Spawn([&](Worker&) {
    GuestStopBlockedScope scope;
    blocked.Set();
    wait_event.WaitFor();
    scope.End();
    GuestStopRegistry::ParkIfStopping();
    ran_after_wait = true;
  });

  REQUIRE(blocked.WaitFor());
  const auto start = steady_clock::now();
  auto result = h.Wait();
  CHECK(steady_clock::now() - start < kBound / 4);
  CHECK(result.status == GuestStopStatus::kStopped);
  CHECK(result.blocked_count == 1);
  CHECK(result.parked_count == 0);
  CHECK(result.stragglers.empty());

  wait_event.Set();
  REQUIRE(h.WaitForParkedBlocks(1));
  auto after = h.Wait();
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
  CHECK(after.blocked_count == 0);
  CHECK(!ran_after_wait.load());
}

TEST_CASE("a thread blocked inside a deferral is a blocked straggler", "[guest_stop]") {
  Event blocked, wait_event;
  std::atomic<bool> ran_after_scope{false};
  Harness h;

  h.Spawn([&](Worker&) {
    {
      GuestStopDeferral deferral;
      GuestStopBlockedScope scope;
      blocked.Set();
      wait_event.WaitFor();
      scope.End();
      GuestStopRegistry::ParkIfStopping();
    }
    ran_after_scope = true;
  });

  REQUIRE(blocked.WaitFor());
  auto during = h.Snapshot();
  CHECK(during.status == GuestStopStatus::kIncomplete);
  CHECK(during.blocked_count == 0);
  REQUIRE(during.stragglers.size() == 1);
  CHECK(during.stragglers[0].in_deferral);
  CHECK(during.stragglers[0].blocked);

  wait_event.Set();
  auto after = h.Wait();
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
  CHECK(!ran_after_scope.load());
}

TEST_CASE("a thread that woke before the request is not counted blocked", "[guest_stop]") {
  Event blocked, wait_event, cleared, resume;
  std::atomic<bool> ran_after_check{false};
  Harness h;

  h.Spawn([&](Worker&) {
    GuestStopBlockedScope scope;
    blocked.Set();
    wait_event.WaitFor();
    scope.End();
    cleared.Set();
    resume.WaitFor();
    GuestStopRegistry::ParkIfStopping();
    ran_after_check = true;
  });

  REQUIRE(blocked.WaitFor());
  wait_event.Set();
  REQUIRE(cleared.WaitFor());

  auto during = h.Snapshot();
  CHECK(during.status == GuestStopStatus::kIncomplete);
  CHECK(during.blocked_count == 0);
  CHECK(during.stragglers.size() == 1);

  resume.Set();
  auto after = h.Wait();
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
  CHECK(after.blocked_count == 0);
  CHECK(!ran_after_check.load());
}

TEST_CASE("a thread that enters a wait after the request parks instead of blocking",
          "[guest_stop]") {
  Event ready, go;
  std::atomic<bool> blocked_anyway{false};
  Harness h;

  h.Spawn([&](Worker&) {
    ready.Set();
    go.WaitFor();
    GuestStopBlockedScope scope;
    blocked_anyway = true;
  });

  REQUIRE(ready.WaitFor());
  auto during = h.Snapshot();
  CHECK(during.status == GuestStopStatus::kIncomplete);
  CHECK(during.blocked_count == 0);
  CHECK(during.stragglers.size() == 1);

  go.Set();
  auto after = h.Wait();
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
  CHECK(after.blocked_count == 0);
  CHECK(!blocked_anyway.load());
}

TEST_CASE("a blocked thread that is woken by the stop wake hook parks", "[guest_stop]") {
  Event blocked, wait_event;
  std::atomic<bool> ran_after_wait{false};
  Harness h;

  h.Spawn(
      [&](Worker&) {
        GuestStopBlockedScope scope;
        blocked.Set();
        wait_event.WaitFor();
        scope.End();
        GuestStopRegistry::ParkIfStopping();
        ran_after_wait = true;
      },
      nullptr, [&] { wait_event.Set(); });

  REQUIRE(blocked.WaitFor());
  auto result = h.Wait();
  CHECK(result.status == GuestStopStatus::kStopped);
  CHECK(result.parked_count + result.blocked_count == 1);
  CHECK(result.stragglers.empty());
  CHECK(h.WaitForParkedBlocks(1));
  CHECK(!ran_after_wait.load());
}

TEST_CASE("a voluntary park before the request is counted parked", "[guest_stop]") {
  std::atomic<bool> ran_after_park{false};
  Harness h;

  h.Spawn([&](Worker&) {
    GuestStopRegistry::ParkCurrentThread();
    ran_after_park = true;
  });

  REQUIRE(h.WaitForParkedBlocks(1));
  auto result = h.Wait();
  CHECK(result.status == GuestStopStatus::kStopped);
  CHECK(result.parked_count == 1);
  CHECK(result.stragglers.empty());
  CHECK(!ran_after_park.load());
}

TEST_CASE("a voluntary park under a deferral does nothing and returns false", "[guest_stop]") {
  Event entered, proceed;
  std::atomic<bool> returned{true};
  std::atomic<bool> ran_after_park{false};
  Harness h;

  h.Spawn([&](Worker&) {
    {
      GuestStopDeferral deferral;
      returned = GuestStopRegistry::ParkCurrentThread();
      ran_after_park = true;
      entered.Set();
      proceed.WaitFor();
    }
  });

  REQUIRE(entered.WaitFor());
  CHECK(!returned.load());
  CHECK(ran_after_park.load());
  CHECK(h.parked_blocks == 0);
  auto during = h.Snapshot();
  CHECK(during.status == GuestStopStatus::kIncomplete);
  CHECK(during.parked_count == 0);

  proceed.Set();
  auto after = h.Wait();
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
}

TEST_CASE("a voluntary park does nothing on a non-guest thread", "[guest_stop]") {
  CHECK(!GuestStopRegistry::ParkCurrentThread());
  CHECK(!GuestStopRegistry::IsGuestThread());
}

TEST_CASE("an alertable wait is never counted blocked while its callback runs", "[guest_stop]") {
  Event waiting, wait_event, in_callback, release_callback;
  std::atomic<bool> ran_after_wait{false};
  Harness h;

  h.Spawn(
      [&](Worker&) {
        GuestStopBlockedScope scope(/*alertable=*/true);
        waiting.Set();
        wait_event.WaitFor();
        in_callback.Set();
        release_callback.WaitFor();
        scope.End();
        GuestStopRegistry::ParkIfStopping();
        ran_after_wait = true;
      },
      nullptr, [&] { wait_event.Set(); });

  REQUIRE(waiting.WaitFor());
  auto during = h.Snapshot();
  REQUIRE(in_callback.WaitFor());
  during = h.Snapshot();
  CHECK(during.status == GuestStopStatus::kIncomplete);
  CHECK(during.blocked_count == 0);
  CHECK(during.stragglers.size() == 1);

  release_callback.Set();
  auto after = h.Wait();
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.parked_count == 1);
  CHECK(after.blocked_count == 0);
  CHECK(!ran_after_wait.load());
}

TEST_CASE("a blocked thread published as exiting is not counted blocked", "[guest_stop]") {
  Event blocked, wait_event;
  Harness h;

  auto entry = h.Spawn([&](Worker&) {
    GuestStopBlockedScope scope;
    blocked.Set();
    wait_event.WaitFor();
    scope.End();
  });

  REQUIRE(blocked.WaitFor());
  h.registry.MarkExiting(entry);
  auto during = h.Snapshot();
  CHECK(during.status == GuestStopStatus::kIncomplete);
  CHECK(during.blocked_count == 0);
  REQUIRE(during.stragglers.size() == 1);
  CHECK(during.stragglers[0].exiting);

  wait_event.Set();
  auto after = h.Wait();
  CHECK(after.status == GuestStopStatus::kStopped);
  CHECK(after.stragglers.empty());
}

TEST_CASE("a voluntary park on an exiting thread returns false", "[guest_stop]") {
  Event done;
  std::atomic<bool> park_result{true};
  std::atomic<bool> can_park{true};
  Harness h;

  h.Spawn(
      [&](Worker& w) {
        h.registry.MarkExiting(w.entry);
        can_park = GuestStopRegistry::CurrentThreadCanPark();
        park_result = GuestStopRegistry::ParkCurrentThread();
        done.Set();
        w.gone->Set();
      },
      nullptr, nullptr, /*auto_exit=*/false);

  REQUIRE(done.WaitFor());
  CHECK(!can_park.load());
  CHECK(!park_result.load());
  CHECK(h.parked_blocks == 0);
}

TEST_CASE("CurrentThreadCanPark is true only where a park would happen", "[guest_stop]") {
  Event done;
  std::atomic<bool> running{false};
  std::atomic<bool> under_deferral{true};
  Harness h;

  CHECK(!GuestStopRegistry::CurrentThreadCanPark());

  h.Spawn([&](Worker&) {
    running = GuestStopRegistry::CurrentThreadCanPark();
    {
      GuestStopDeferral deferral;
      under_deferral = GuestStopRegistry::CurrentThreadCanPark();
    }
    done.Set();
  });

  REQUIRE(done.WaitFor());
  CHECK(running.load());
  CHECK(!under_deferral.load());
}

TEST_CASE("a woken thread whose exit another thread published blocks at the check",
          "[guest_stop]") {
  Event blocked, wait_event;
  std::atomic<bool> ran_after_check{false};
  Harness h;

  auto entry = h.Spawn(
      [&](Worker& w) {
        GuestStopBlockedScope scope;
        blocked.Set();
        wait_event.WaitFor();
        scope.End();
        GuestStopRegistry::ParkIfStopping();
        ran_after_check = true;
        w.gone->Set();
      },
      nullptr, nullptr, /*auto_exit=*/false);

  REQUIRE(blocked.WaitFor());
  auto request = h.Snapshot();
  CHECK(request.blocked_count == 1);
  h.registry.MarkExiting(entry);

  wait_event.Set();
  REQUIRE(h.WaitForParkedBlocks(1));
  CHECK(!ran_after_check.load());
  auto after = h.Snapshot();
  CHECK(after.status == GuestStopStatus::kIncomplete);
  CHECK(after.parked_count == 0);
  REQUIRE(after.stragglers.size() == 1);
  CHECK(after.stragglers[0].exiting);
}

TEST_CASE("a thread that publishes its own exit passes stop checks", "[guest_stop]") {
  Event exiting, proceed;
  std::atomic<bool> passed_check{false};
  Harness h;

  h.Spawn(
      [&](Worker& w) {
        h.registry.MarkExiting(w.entry);
        exiting.Set();
        proceed.WaitFor();
        GuestStopRegistry::ParkIfStopping();
        GuestStopBlockedScope scope;
        passed_check = true;
        w.gone->Set();
      },
      nullptr, nullptr, /*auto_exit=*/false);

  REQUIRE(exiting.WaitFor());
  h.Snapshot();
  proceed.Set();
  auto after = h.Wait();
  CHECK(passed_check.load());
  CHECK(h.parked_blocks == 0);
  CHECK(after.status == GuestStopStatus::kStopped);
}
