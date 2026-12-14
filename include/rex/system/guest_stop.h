#pragma once
/**
 * @file        guest_stop.h
 * @brief       Park-or-exit stop protocol for guest threads
 *
 * A host about to end the process can ask every guest thread to exit or to park outside any
 * GuestStopDeferral scope. Parking is irreversible and parked threads keep their locks, so do
 * not wait on them or call KernelState::TerminateTitle afterwards.
 *
 * @copyright   Copyright (c) 2026 Tom Clay
 * @license     BSD 3-Clause License
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace rex::system {

enum class GuestStopStatus : uint8_t {
  kStopped,
  kIncomplete,
  /// The registry could not be read before the deadline; nothing is proved.
  kUnknown,
};

struct GuestStopStraggler {
  uint32_t thread_id = 0;
  std::string name;
  bool name_known = false;
  /// Advisory: read without ordering, so it can lag a thread that just left a scope.
  bool in_deferral = false;
  bool exiting = false;
  /// In a guest wait or delay while holding a deferral; advisory like in_deferral.
  bool blocked = false;
};

struct GuestStopResult {
  GuestStopStatus status = GuestStopStatus::kUnknown;
  uint32_t parked_count = 0;
  uint32_t exited_count = 0;
  uint32_t unstarted_count = 0;
  uint32_t exited_in_deferral_count = 0;
  uint32_t created_after_stop_count = 0;
  uint32_t blocked_count = 0;
  std::vector<GuestStopStraggler> stragglers;
};

struct GuestStopShared;

/// Per-thread record. Owned jointly by the thread, its thread-local binding
/// (which outlives stack unwinding) and the registry.
class GuestStopEntry {
 public:
  enum class Phase : uint8_t { kUnstarted, kRunning, kParked, kExiting, kGone, kRetired };

  using WakeFn = std::function<void()>;
  using ObserveGoneFn = std::function<bool(std::chrono::steady_clock::time_point)>;

  GuestStopEntry(std::shared_ptr<GuestStopShared> shared, uint32_t thread_id, bool late)
      : shared_(std::move(shared)), thread_id_(thread_id), late_(late) {}

  uint32_t thread_id() const { return thread_id_; }
  Phase phase() const { return phase_.load(std::memory_order_seq_cst); }
  uint32_t deferral_depth() const { return deferral_depth_.load(std::memory_order_relaxed); }

  void SetName(std::string name);

  /// A dormant thread that has not begun executing counts as stopped; any other unstarted
  /// thread is waited for.
  void SetDormant(bool dormant) { dormant_.store(dormant, std::memory_order_seq_cst); }

  /// Both hooks must keep the native thread object alive. Without observe_gone, exit is
  /// observed through the thread's own final teardown.
  void SetNativeHooks(WakeFn wake, ObserveGoneFn observe_gone = nullptr);

 private:
  friend class GuestStopRegistry;
  friend class GuestStopDeferral;
  friend class GuestStopBlockedScope;
  friend struct GuestStopThreadHold;

  bool HasGoneHook();
  bool TryGetName(std::string* out) const;
  void TryWake();
  bool ObserveGone(std::chrono::steady_clock::time_point deadline);
  bool Park(bool block_if_exiting);

  const std::shared_ptr<GuestStopShared> shared_;
  const uint32_t thread_id_;
  const bool late_;  // registered after the stop was requested
  std::atomic<bool> dormant_{false};
  std::atomic<Phase> phase_{Phase::kUnstarted};
  // Written only by the owning thread.
  std::atomic<uint32_t> deferral_depth_{0};
  // blocked_ is set only outside a deferral and pairs seq_cst with the stop flag.
  std::atomic<bool> blocked_{false};
  std::atomic<bool> deferral_blocked_{false};
  std::atomic<bool> self_exiting_{false};
  std::atomic<bool> exit_after_stop_{false};
  std::atomic<bool> unclean_exit_{false};

  mutable std::mutex name_mutex_;
  std::string name_;

  std::mutex hooks_mutex_;
  WakeFn wake_;
  ObserveGoneFn observe_gone_;
};

/// Nestable scope in which a stop request neither exits nor parks the calling guest thread; it
/// parks when the outermost scope ends. Release it on the thread that acquired it, or that
/// thread stays deferred and is reported as a straggler.
class GuestStopDeferral {
 public:
  GuestStopDeferral() noexcept;
  ~GuestStopDeferral();
  GuestStopDeferral(const GuestStopDeferral&) = delete;
  GuestStopDeferral& operator=(const GuestStopDeferral&) = delete;
};

/// Marks the calling guest thread as blocked in a guest wait or delay. Place it directly around
/// the kernel block, call End() as soon as it returns, then run ParkIfStopping with no guest
/// code in between.
class GuestStopBlockedScope {
 public:
  /// With alertable set the thread is never marked blocked; the stop's wake interrupts the wait.
  explicit GuestStopBlockedScope(bool alertable = false) noexcept;
  ~GuestStopBlockedScope() { End(); }
  GuestStopBlockedScope(const GuestStopBlockedScope&) = delete;
  GuestStopBlockedScope& operator=(const GuestStopBlockedScope&) = delete;

  void End() noexcept;

 private:
  GuestStopEntry* entry_ = nullptr;
  bool deferred_ = false;
};

class GuestStopRegistry {
 public:
  /// Called after a thread is parked and must block; the default blocks forever. A replacement
  /// may return (tests).
  using BlockFn = std::function<void()>;

  explicit GuestStopRegistry(BlockFn block = nullptr);
  ~GuestStopRegistry();
  GuestStopRegistry(const GuestStopRegistry&) = delete;
  GuestStopRegistry& operator=(const GuestStopRegistry&) = delete;

  /// Safe at any time, including after a stop was requested; such a thread parks before running.
  /// Takes the registry mutex.
  std::shared_ptr<GuestStopEntry> Register(uint32_t thread_id);

  /// Marks the entry of a thread that never ran and is being destroyed.
  void Retire(const std::shared_ptr<GuestStopEntry>& entry);

  /// Call on the new thread before guest code; parks instead of returning if a stop was requested.
  void BeginExecution(const std::shared_ptr<GuestStopEntry>& entry);

  /// Call once the thread is past the point where guest code can run. The host counts it exited
  /// only once the native thread is observed gone.
  void MarkExiting(const std::shared_ptr<GuestStopEntry>& entry);

  /// Parks if a stop was requested and no deferral is held; never returns in production.
  static void ParkIfStopping();

  /// Parks the calling guest thread now and irreversibly, before any stop request; a later
  /// RequestStopAndWait counts it in parked_count. Returns false and does nothing on a non-guest
  /// thread, while a deferral is held, or once exiting; true only if the block hook returns.
  static bool ParkCurrentThread();

  /// True exactly when ParkCurrentThread would park now. The caller must not enter a deferral
  /// between a true result and the park.
  static bool CurrentThreadCanPark();

  /// Drops the calling thread's binding without publishing it gone, for exit paths that never
  /// unwind (Windows ExitThread); the host observes the native thread itself.
  static void ReleaseCurrentThreadBinding();

  /// True when a stop is requested for this guest thread, even while a deferral is held.
  static bool StopRequestedForCurrentThread();

  static bool IsGuestThread();

  /// Host threads only, one caller at a time; irreversible and idempotent. Requests the stop and
  /// waits until no thread is running (other than blocked outside a deferral), starting or exiting
  /// unobserved, or the deadline passes.
  GuestStopResult RequestStopAndWait(std::chrono::steady_clock::time_point deadline);

 private:
  const std::shared_ptr<GuestStopShared> shared_;

  std::timed_mutex host_mutex_;
  // Taken by Register and by the host only; guest threads never take it on
  // stop, wait or exit paths.
  std::timed_mutex mutex_;
  std::vector<std::shared_ptr<GuestStopEntry>> entries_;
};

}  // namespace rex::system
