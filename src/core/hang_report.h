/**
 * @file        core/hang_report.h
 * @brief       Internal freeze reporter: logs guest call chains when frames stop.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include <rex/ppc/func.h>

namespace rex::detail {

// Call once per presented guest frame; the first call starts the watchdog.
void NoteGuestFrame();

// Call before tearing down the kernel state and logger. The watchdog does not restart.
void StopHangReport();

// The table must outlive the process.
void SetHangFunctionMappings(const PPCFuncMapping* table);

inline constexpr size_t kMaxChainFrames = 32;

// `stack` holds the big-endian guest bytes starting at stack_low. Returns how many
// addresses it wrote to `out`: lr, then each saved return address.
size_t WalkGuestCallChain(std::span<const uint8_t> stack, uint32_t stack_low, uint32_t r1,
                          uint32_t lr, std::span<uint32_t> out);

class FunctionIndex {
 public:
  // `table` ends at the first entry whose guest address is 0; entries without a
  // host function are skipped.
  static FunctionIndex FromMappings(const PPCFuncMapping* table);

  // Returns 0 when no start is close enough below address to contain it.
  uint32_t FindStart(uint32_t address) const;

 private:
  std::vector<uint32_t> starts_;
};

std::string FormatGuestAddress(const FunctionIndex& index, uint32_t address);

class StallTracker {
 public:
  enum class Event { kNone, kStalled, kCleared };
  struct Result {
    Event event = Event::kNone;
    std::chrono::seconds stalled{0};
  };

  // `frames` must be at least 1. A threshold of 0 or less is off.
  Result Update(uint64_t frames, std::chrono::steady_clock::time_point now,
                std::chrono::seconds threshold);

 private:
  bool reported_ = false;
  uint64_t frames_ = 0;
  std::chrono::steady_clock::time_point progress_at_{};
};

}  // namespace rex::detail
