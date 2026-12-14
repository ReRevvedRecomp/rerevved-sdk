/**
 * @file        guest_stop.cpp
 * @brief       Park-or-exit stop protocol for guest threads
 *
 * Each handshake is a store-load pair: the guest publishes its state then reads the stop flag,
 * the host sets the flag then reads the state. All are seq_cst so one side sees the other. Deferral
 * depth is outside the pairs: the host only uses it to choose wakes and label stragglers.
 *
 * @copyright   Copyright (c) 2026 Tom Clay
 * @license     BSD 3-Clause License
 */

#include <algorithm>
#include <condition_variable>
#include <limits>
#include <semaphore>
#include <utility>

#include <rex/system/guest_stop.h>

namespace rex::system {

// Shared by the registry and every entry, so guest threads that outlive the registry's owner
// during stack unwinding still touch live memory.
struct GuestStopShared {
  GuestStopRegistry::BlockFn block;
  std::atomic<bool> stop_requested{false};
  std::counting_semaphore<std::numeric_limits<int>::max()> progress{0};
};

// Destroyed at thread-local teardown, after stack unwinding: the thread can no longer run guest
// code or unwind a deferral.
struct GuestStopThreadHold {
  std::shared_ptr<GuestStopEntry> entry;

  ~GuestStopThreadHold() {
    if (!entry) {
      return;
    }
    entry->phase_.store(GuestStopEntry::Phase::kGone, std::memory_order_seq_cst);
    if (entry->shared_->stop_requested.load(std::memory_order_seq_cst)) {
      entry->shared_->progress.release();
    }
  }
};

namespace {

// Trivially destructible, so deferral scopes can read it while the stack unwinds; the hold keeps
// the entry and its shared state alive until thread-local teardown.
thread_local GuestStopEntry* current_stop_entry_ = nullptr;
thread_local GuestStopThreadHold current_stop_hold_;

void BlockForever() {
  std::mutex mutex;
  std::condition_variable cv;
  std::unique_lock<std::mutex> lock(mutex);
  for (;;) {
    cv.wait(lock, [] { return false; });
  }
}

// The phase is read after the mark, so a thread another thread already
// published as exiting is never counted.
bool IsBlockedStopped(const GuestStopEntry& entry, const std::atomic<bool>& blocked) {
  return blocked.load(std::memory_order_seq_cst) && entry.deferral_depth() == 0 &&
         entry.phase() == GuestStopEntry::Phase::kRunning;
}

}  // namespace

void GuestStopEntry::SetName(std::string name) {
  std::lock_guard<std::mutex> lock(name_mutex_);
  name_ = std::move(name);
}

bool GuestStopEntry::TryGetName(std::string* out) const {
  std::unique_lock<std::mutex> lock(name_mutex_, std::try_to_lock);
  if (!lock.owns_lock() || name_.empty()) {
    return false;
  }
  *out = name_;
  return true;
}

void GuestStopEntry::SetNativeHooks(WakeFn wake, ObserveGoneFn observe_gone) {
  std::lock_guard<std::mutex> lock(hooks_mutex_);
  wake_ = std::move(wake);
  observe_gone_ = std::move(observe_gone);
}

bool GuestStopEntry::HasGoneHook() {
  std::unique_lock<std::mutex> lock(hooks_mutex_, std::try_to_lock);
  return lock.owns_lock() && observe_gone_;
}

void GuestStopEntry::TryWake() {
  WakeFn wake;
  {
    std::unique_lock<std::mutex> lock(hooks_mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
      return;
    }
    wake = wake_;
  }
  if (wake) {
    wake();
  }
}

bool GuestStopEntry::ObserveGone(std::chrono::steady_clock::time_point deadline) {
  if (phase() == Phase::kGone) {
    return true;
  }
  ObserveGoneFn observe;
  {
    std::unique_lock<std::mutex> lock(hooks_mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
      return false;
    }
    observe = observe_gone_;
  }
  return observe && observe(deadline);
}

bool GuestStopEntry::Park(bool block_if_exiting) {
  // Only a running thread parks. An exiting thread must finish leaving, including scope
  // destructors run while its stack unwinds; at a stop check, one whose exit another thread
  // published blocks instead of returning to guest code.
  Phase expected = Phase::kRunning;
  if (!phase_.compare_exchange_strong(expected, Phase::kParked, std::memory_order_seq_cst)) {
    if (block_if_exiting && expected == Phase::kExiting &&
        !self_exiting_.load(std::memory_order_seq_cst) &&
        shared_->stop_requested.load(std::memory_order_seq_cst)) {
      shared_->block();
    }
    return false;
  }
  if (shared_->stop_requested.load(std::memory_order_seq_cst)) {
    shared_->progress.release();
  }
  shared_->block();
  return true;
}

// No locked instruction: the depth has one writer and the outermost exit is one load of the stop
// flag. A scope released on another thread never touches the thread that acquired it.
GuestStopDeferral::GuestStopDeferral() noexcept {
  GuestStopEntry* entry = current_stop_entry_;
  if (entry) {
    entry->deferral_depth_.store(entry->deferral_depth_.load(std::memory_order_relaxed) + 1,
                                 std::memory_order_relaxed);
  }
}

GuestStopDeferral::~GuestStopDeferral() {
  GuestStopEntry* entry = current_stop_entry_;
  if (!entry) {
    return;
  }
  const uint32_t held = entry->deferral_depth_.load(std::memory_order_relaxed);
  if (held == 0) {
    return;
  }
  const uint32_t depth = held - 1;
  entry->deferral_depth_.store(depth, std::memory_order_relaxed);
  // A stale false only delays the park to the next check site or deferral exit.
  if (depth == 0 && entry->shared_->stop_requested.load(std::memory_order_acquire)) {
    entry->Park(/*block_if_exiting=*/false);
  }
}

GuestStopBlockedScope::GuestStopBlockedScope(bool alertable) noexcept {
  GuestStopEntry* entry = current_stop_entry_;
  if (!entry) {
    return;
  }
  if (entry->deferral_depth() > 0) {
    entry_ = entry;
    deferred_ = true;
    entry->deferral_blocked_.store(true, std::memory_order_relaxed);
    return;
  }
  if (alertable) {
    if (entry->shared_->stop_requested.load(std::memory_order_seq_cst)) {
      entry->Park(/*block_if_exiting=*/true);
    }
    return;
  }
  entry_ = entry;
  entry->blocked_.store(true, std::memory_order_seq_cst);
  // A request that raced in before the mark is visible here: park rather than
  // block, since the host may have read blocked before this store.
  if (entry->shared_->stop_requested.load(std::memory_order_seq_cst)) {
    entry->Park(/*block_if_exiting=*/true);
  }
}

void GuestStopBlockedScope::End() noexcept {
  GuestStopEntry* entry = entry_;
  if (!entry) {
    return;
  }
  entry_ = nullptr;
  if (deferred_) {
    entry->deferral_blocked_.store(false, std::memory_order_relaxed);
  } else {
    entry->blocked_.store(false, std::memory_order_seq_cst);
  }
}

GuestStopRegistry::GuestStopRegistry(BlockFn block) : shared_(std::make_shared<GuestStopShared>()) {
  shared_->block = block ? std::move(block) : BlockFn(BlockForever);
}

GuestStopRegistry::~GuestStopRegistry() = default;

std::shared_ptr<GuestStopEntry> GuestStopRegistry::Register(uint32_t thread_id) {
  std::lock_guard<std::timed_mutex> lock(mutex_);
  const bool late = shared_->stop_requested.load(std::memory_order_seq_cst);
  auto entry = std::make_shared<GuestStopEntry>(shared_, thread_id, late);
  if (!late) {
    // Drop records of threads that are provably gone. After a stop they stay so later snapshots
    // keep reporting them.
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                  [](const std::shared_ptr<GuestStopEntry>& e) {
                                    bool drop = false;
                                    switch (e->phase()) {
                                      case GuestStopEntry::Phase::kRetired:
                                      case GuestStopEntry::Phase::kGone:
                                        drop = true;
                                        break;
                                      case GuestStopEntry::Phase::kExiting:
                                        drop =
                                            e->ObserveGone(std::chrono::steady_clock::time_point{});
                                        break;
                                      default:
                                        break;
                                    }
                                    if (drop) {
                                      e->SetNativeHooks(nullptr, nullptr);
                                    }
                                    return drop;
                                  }),
                   entries_.end());
  }
  entries_.push_back(entry);
  return entry;
}

void GuestStopRegistry::Retire(const std::shared_ptr<GuestStopEntry>& entry) {
  GuestStopEntry::Phase expected = GuestStopEntry::Phase::kUnstarted;
  entry->phase_.compare_exchange_strong(expected, GuestStopEntry::Phase::kRetired);
}

void GuestStopRegistry::BeginExecution(const std::shared_ptr<GuestStopEntry>& entry) {
  current_stop_hold_.entry = entry;
  current_stop_entry_ = entry.get();
  entry->phase_.store(GuestStopEntry::Phase::kRunning, std::memory_order_seq_cst);
  if (shared_->stop_requested.load(std::memory_order_seq_cst)) {
    entry->Park(/*block_if_exiting=*/false);
  }
}

void GuestStopRegistry::MarkExiting(const std::shared_ptr<GuestStopEntry>& entry) {
  // Self-exit only when published on the thread's own stack, not by another thread's terminate.
  if (current_stop_entry_ == entry.get()) {
    entry->self_exiting_.store(true, std::memory_order_seq_cst);
  }
  if (shared_->stop_requested.load(std::memory_order_seq_cst)) {
    entry->exit_after_stop_.store(true, std::memory_order_seq_cst);
    if (entry->deferral_depth() > 0) {
      entry->unclean_exit_.store(true, std::memory_order_seq_cst);
    }
  }
  // Never move a thread back from gone (another thread may terminate it late).
  auto phase = entry->phase_.load(std::memory_order_seq_cst);
  while (phase != GuestStopEntry::Phase::kGone &&
         !entry->phase_.compare_exchange_weak(phase, GuestStopEntry::Phase::kExiting,
                                              std::memory_order_seq_cst)) {}
  if (shared_->stop_requested.load(std::memory_order_seq_cst)) {
    shared_->progress.release();
  }
}

void GuestStopRegistry::ParkIfStopping() {
  GuestStopEntry* entry = current_stop_entry_;
  if (!entry || !entry->shared_->stop_requested.load(std::memory_order_seq_cst) ||
      entry->deferral_depth() > 0) {
    return;
  }
  entry->Park(/*block_if_exiting=*/true);
}

bool GuestStopRegistry::ParkCurrentThread() {
  GuestStopEntry* entry = current_stop_entry_;
  if (!entry || entry->deferral_depth() > 0) {
    return false;
  }
  return entry->Park(/*block_if_exiting=*/false);
}

bool GuestStopRegistry::CurrentThreadCanPark() {
  GuestStopEntry* entry = current_stop_entry_;
  return entry && entry->deferral_depth() == 0 && entry->phase() == GuestStopEntry::Phase::kRunning;
}

void GuestStopRegistry::ReleaseCurrentThreadBinding() {
  current_stop_entry_ = nullptr;
  current_stop_hold_.entry.reset();
}

bool GuestStopRegistry::StopRequestedForCurrentThread() {
  GuestStopEntry* entry = current_stop_entry_;
  return entry && entry->shared_->stop_requested.load(std::memory_order_seq_cst);
}

bool GuestStopRegistry::IsGuestThread() {
  return current_stop_entry_ != nullptr;
}

GuestStopResult GuestStopRegistry::RequestStopAndWait(
    std::chrono::steady_clock::time_point deadline) {
  GuestStopResult result;

  if (IsGuestThread()) {
    return result;
  }

  // One immediate attempt first, so a passed deadline still reads an uncontended registry. The
  // only lock a guest can hold on these paths is the registry mutex, inside Register.
  auto try_lock_until = [&](std::unique_lock<std::timed_mutex>& lk) {
    return lk.try_lock() || lk.try_lock_until(deadline);
  };
  std::unique_lock<std::timed_mutex> host_lock(host_mutex_, std::defer_lock);
  if (!try_lock_until(host_lock)) {
    return result;
  }
  std::unique_lock<std::timed_mutex> lock(mutex_, std::defer_lock);
  if (!try_lock_until(lock)) {
    return result;
  }
  shared_->stop_requested.store(true, std::memory_order_seq_cst);
  std::vector<std::shared_ptr<GuestStopEntry>> snapshot = entries_;
  lock.unlock();

  // Interrupt alertable waits outside a deferral; a thread inside one must finish its real wait.
  // Bulk object signaling would change what protected waits observe.
  for (const auto& entry : snapshot) {
    if (entry->phase() == GuestStopEntry::Phase::kRunning && entry->deferral_depth() == 0) {
      entry->TryWake();
    }
  }

  auto evaluate = [](const std::shared_ptr<GuestStopEntry>& entry, GuestStopEntry** hooked_exit) {
    switch (entry->phase()) {
      case GuestStopEntry::Phase::kRunning:
        return !IsBlockedStopped(*entry, entry->blocked_);
      case GuestStopEntry::Phase::kUnstarted:
        return !entry->dormant_.load(std::memory_order_seq_cst);
      case GuestStopEntry::Phase::kExiting:
        if (entry->ObserveGone(std::chrono::steady_clock::time_point{})) {
          auto expected = GuestStopEntry::Phase::kExiting;
          entry->phase_.compare_exchange_strong(expected, GuestStopEntry::Phase::kGone);
          return false;
        }
        if (!*hooked_exit && entry->HasGoneHook()) {
          *hooked_exit = entry.get();
        }
        return true;
      default:
        return false;
    }
  };

  for (;;) {
    for (;;) {
      if (lock.try_lock()) {
        snapshot = entries_;
        lock.unlock();
      }
      bool any_pending = false;
      GuestStopEntry* hooked_exit = nullptr;
      for (const auto& entry : snapshot) {
        any_pending = evaluate(entry, &hooked_exit) || any_pending;
      }
      if (!any_pending || std::chrono::steady_clock::now() >= deadline) {
        break;
      }
      bool only_hooked_exits = hooked_exit != nullptr;
      for (const auto& entry : snapshot) {
        const auto phase = entry->phase();
        if ((phase == GuestStopEntry::Phase::kRunning &&
             !IsBlockedStopped(*entry, entry->blocked_)) ||
            (phase == GuestStopEntry::Phase::kUnstarted &&
             !entry->dormant_.load(std::memory_order_seq_cst)) ||
            (phase == GuestStopEntry::Phase::kExiting && entry.get() != hooked_exit &&
             !entry->HasGoneHook())) {
          only_hooked_exits = false;
          break;
        }
      }
      if (only_hooked_exits) {
        (void)hooked_exit->ObserveGone(deadline);
      } else {
        (void)shared_->progress.try_acquire_until(deadline);
      }
    }

    if (!try_lock_until(lock)) {
      return GuestStopResult{};
    }
    snapshot = entries_;
    lock.unlock();

    // Classify and decide from the same snapshot, so a thread counted blocked
    // that has woken and not yet parked is waited for rather than reported.
    GuestStopResult candidate;
    for (const auto& entry : snapshot) {
      auto phase = entry->phase();
      if (phase == GuestStopEntry::Phase::kExiting &&
          entry->ObserveGone(std::chrono::steady_clock::time_point{})) {
        auto expected = GuestStopEntry::Phase::kExiting;
        entry->phase_.compare_exchange_strong(expected, GuestStopEntry::Phase::kGone);
        phase = entry->phase();
      }
      if (entry->late_ && phase != GuestStopEntry::Phase::kRetired) {
        ++candidate.created_after_stop_count;
      }
      switch (phase) {
        case GuestStopEntry::Phase::kParked:
          ++candidate.parked_count;
          break;
        case GuestStopEntry::Phase::kUnstarted:
          if (entry->dormant_.load(std::memory_order_seq_cst)) {
            ++candidate.unstarted_count;
            break;
          }
          [[fallthrough]];
        case GuestStopEntry::Phase::kRunning:
          if (IsBlockedStopped(*entry, entry->blocked_)) {
            ++candidate.blocked_count;
            break;
          }
          [[fallthrough]];
        case GuestStopEntry::Phase::kExiting: {
          GuestStopStraggler straggler;
          straggler.thread_id = entry->thread_id();
          straggler.name_known = entry->TryGetName(&straggler.name);
          straggler.in_deferral = entry->deferral_depth() > 0;
          straggler.exiting = phase == GuestStopEntry::Phase::kExiting;
          straggler.blocked = entry->deferral_blocked_.load(std::memory_order_relaxed);
          candidate.stragglers.push_back(std::move(straggler));
          break;
        }
        case GuestStopEntry::Phase::kGone:
          if (entry->exit_after_stop_.load(std::memory_order_seq_cst)) {
            ++candidate.exited_count;
          }
          break;
        case GuestStopEntry::Phase::kRetired:
          break;
      }
      if (entry->unclean_exit_.load(std::memory_order_seq_cst)) {
        ++candidate.exited_in_deferral_count;
      }
    }
    candidate.status = (candidate.stragglers.empty() && candidate.exited_in_deferral_count == 0)
                           ? GuestStopStatus::kStopped
                           : GuestStopStatus::kIncomplete;
    if (candidate.stragglers.empty() || std::chrono::steady_clock::now() >= deadline) {
      return candidate;
    }
  }
}

}  // namespace rex::system
