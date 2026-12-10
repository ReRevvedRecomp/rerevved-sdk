/**
 * @file        core/hang_report.cpp
 * @brief       Freeze reporter: logs guest call chains when frames stop.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "hang_report.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/system/kernel_state.h>
#include <rex/thread.h>

#include "crash_report.h"

REXCVAR_DEFINE_INT32(hang_report_seconds, 15, "Log",
                     "Seconds without a presented guest frame before a hang report is logged "
                     "(0 = off)")
    .range(0, 3600);

namespace rex::detail {

namespace {

// The back chain of a 360 frame is at least 8-byte aligned.
constexpr uint32_t kStackAlignment = 8;
// A start farther below an address than this is a different region, not its owner.
constexpr uint32_t kMaxSymbolSpan = 0x20000;
constexpr auto kLockWait = std::chrono::seconds(2);

uint32_t ReadBe32(std::span<const uint8_t> stack, uint32_t stack_low, uint32_t address) {
  return memory::load_and_swap<uint32_t>(stack.data() + (address - stack_low));
}

// Trivially destructible, so the detached watchdog can outlive static teardown.
std::atomic<uint64_t> g_frames{0};
std::atomic<bool> g_stopped{false};
std::atomic<const PPCFuncMapping*> g_mappings{nullptr};

// Held for each report. Leaked so no destructor runs under the watchdog.
std::timed_mutex& ReportMutex() {
  static auto* mutex = new std::timed_mutex;
  return *mutex;
}

constexpr size_t kMaxThreads = 256;

// Plain data, so the thread-list visitor writes without allocating.
struct ThreadSnapshot {
  uint32_t thread_id;
  uint32_t count;
  uint32_t chain[kMaxChainFrames + 1];
};

struct SnapshotSink {
  ThreadSnapshot* threads;
  size_t count;
  size_t skipped;
};

void AddThread(void* context, const system::KernelState::GuestThreadView& view) {
  auto& sink = *static_cast<SnapshotSink*>(context);
  if (sink.count == kMaxThreads) {
    ++sink.skipped;
    return;
  }
  ThreadSnapshot& thread = sink.threads[sink.count++];
  thread.thread_id = view.thread_id;
  thread.count = static_cast<uint32_t>(WalkGuestCallChain(
      {view.stack_bytes, view.stack_size}, view.stack_low, view.r1, view.lr, thread.chain));
}

std::string ChainText(const FunctionIndex& index, const ThreadSnapshot& thread) {
  if (thread.count == 0) {
    return "(no guest frames)";
  }
  std::string text;
  for (uint32_t i = 0; i < thread.count; ++i) {
    if (i) {
      text += " <- ";
    }
    text += FormatGuestAddress(index, thread.chain[i]);
  }
  return text;
}

void ReportHang(uint64_t frames, std::chrono::seconds stalled) {
  // Storage is reserved before the lock, which the visitor must not allocate under.
  std::vector<ThreadSnapshot> threads(kMaxThreads);
  SnapshotSink sink{threads.data(), 0, 0};
  auto* kernel = rex::system::kernel_state();
  const bool listed = !kernel || kernel->VisitGuestThreads(kLockWait, AddThread, &sink);

  REXLOG_WARN("Hang: no guest frame for {} s (frames={})", stalled.count(), frames);
  const std::string context = CrashContextLine();
  if (!context.empty()) {
    REXLOG_WARN("{}", context);
  }
  if (!listed) {
    REXLOG_WARN("Hang: thread list busy; guest call chains skipped");
    return;
  }
  const FunctionIndex index =
      FunctionIndex::FromMappings(g_mappings.load(std::memory_order_acquire));
  for (size_t i = 0; i < sink.count; ++i) {
    REXLOG_WARN("Hang thread {}: {}", threads[i].thread_id, ChainText(index, threads[i]));
  }
  if (sink.skipped) {
    REXLOG_WARN("Hang: thread list full; {} guest threads skipped", sink.skipped);
  }
}

// Detached and stateless apart from the atomics above, so nothing is joined or
// destroyed at process exit. After StopHangReport it touches no runtime state.
void WatchdogMain() {
  try {
    REXLOG_INFO("Hang reporter armed: threshold {} s, watchdog thread {}",
                REXCVAR_GET(hang_report_seconds), rex::thread::current_thread_system_id());
    StallTracker tracker;
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      if (g_stopped.load(std::memory_order_acquire)) {
        return;
      }
      const uint64_t frames = g_frames.load(std::memory_order_relaxed);
      const auto result = tracker.Update(frames, std::chrono::steady_clock::now(),
                                         std::chrono::seconds(REXCVAR_GET(hang_report_seconds)));
      if (result.event == StallTracker::Event::kNone) {
        continue;
      }
      std::lock_guard lock(ReportMutex());
      if (g_stopped.load(std::memory_order_acquire)) {
        return;
      }
      if (result.event == StallTracker::Event::kStalled) {
        ReportHang(frames, result.stalled);
      } else {
        REXLOG_WARN("Hang cleared: guest frames resumed after {} s (frames={})",
                    result.stalled.count(), frames);
      }
    }
  } catch (...) {
    // A failed report ends the watchdog rather than reach std::terminate.
  }
}

}  // namespace

void StopHangReport() {
  g_stopped.store(true, std::memory_order_release);
  if (g_frames.load(std::memory_order_relaxed) == 0) {
    return;
  }
  // A report stuck on a hung thread must not block shutdown, so give up after a wait.
  if (ReportMutex().try_lock_for(std::chrono::seconds(2))) {
    ReportMutex().unlock();
  }
}

void SetHangFunctionMappings(const PPCFuncMapping* table) {
  g_mappings.store(table, std::memory_order_release);
}

void NoteGuestFrame() {
  if (g_frames.fetch_add(1, std::memory_order_relaxed) == 0) {
    try {
      // Created here so shutdown never waits on its lazy initialization.
      ReportMutex();
      std::thread(WatchdogMain).detach();
    } catch (...) {}
  }
}

size_t WalkGuestCallChain(std::span<const uint8_t> stack, uint32_t stack_low, uint32_t r1,
                          uint32_t lr, std::span<uint32_t> out) {
  size_t count = 0;
  if (lr && count < out.size()) {
    out[count++] = lr;
  }
  const uint64_t stack_high = uint64_t{stack_low} + stack.size();
  auto readable = [&](uint64_t address) {
    return address >= stack_low && address + 4 <= stack_high;
  };
  uint32_t frame = r1;
  while (count < out.size()) {
    if (frame % kStackAlignment != 0 || !readable(frame)) {
      break;
    }
    const uint32_t caller = ReadBe32(stack, stack_low, frame);
    if (caller <= frame || caller % kStackAlignment != 0 || caller < 8 || caller > stack_high ||
        !readable(uint64_t{caller} - 8)) {
      break;
    }
    // The 360 ABI saves a function's LR 8 bytes below its caller's stack pointer.
    const uint32_t return_address = ReadBe32(stack, stack_low, caller - 8);
    if (!return_address) {
      break;
    }
    out[count++] = return_address;
    frame = caller;
  }
  return count;
}

FunctionIndex FunctionIndex::FromMappings(const PPCFuncMapping* table) {
  std::vector<uint32_t> starts;
  for (size_t i = 0; table && table[i].guest != 0; ++i) {
    if (table[i].host) {
      starts.push_back(static_cast<uint32_t>(table[i].guest));
    }
  }
  std::sort(starts.begin(), starts.end());
  FunctionIndex index;
  index.starts_ = std::move(starts);
  return index;
}

uint32_t FunctionIndex::FindStart(uint32_t address) const {
  const auto next = std::upper_bound(starts_.begin(), starts_.end(), address);
  if (next == starts_.begin()) {
    return 0;
  }
  const uint32_t start = *(next - 1);
  return address - start <= kMaxSymbolSpan ? start : 0;
}

std::string FormatGuestAddress(const FunctionIndex& index, uint32_t address) {
  const uint32_t start = index.FindStart(address);
  if (!start) {
    return fmt::format("0x{:08X}", address);
  }
  return fmt::format("0x{:08X}(sub_{:08X}+0x{:X})", address, start, address - start);
}

StallTracker::Result StallTracker::Update(uint64_t frames,
                                          std::chrono::steady_clock::time_point now,
                                          std::chrono::seconds threshold) {
  Result result;
  if (frames != frames_) {
    if (reported_ && threshold.count() > 0) {
      result = {Event::kCleared,
                std::chrono::duration_cast<std::chrono::seconds>(now - progress_at_)};
    }
    reported_ = false;
    frames_ = frames;
    progress_at_ = now;
    return result;
  }
  if (threshold.count() <= 0) {
    reported_ = false;
    return result;
  }
  const auto stalled = now - progress_at_;
  if (!reported_ && stalled >= threshold) {
    reported_ = true;
    result = {Event::kStalled, std::chrono::duration_cast<std::chrono::seconds>(stalled)};
  }
  return result;
}

}  // namespace rex::detail
