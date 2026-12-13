/**
 * @file        tests/unit/core/hang_report_test.cpp
 * @brief       Unit tests for the hang reporter's call-chain walker, symbolizer
 *              and stall state machine.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <chrono>
#include <cstdint>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/hang_report.h"

using namespace std::chrono_literals;
using rex::detail::FormatGuestAddress;
using rex::detail::FunctionIndex;
using rex::detail::StallTracker;
using rex::detail::WalkGuestCallChain;

namespace {

constexpr uint32_t kLow = 0x70010000;
constexpr uint32_t kSize = 0x1000;

struct FakeStack {
  std::vector<uint8_t> bytes = std::vector<uint8_t>(kSize, 0);

  void Put(uint32_t address, uint32_t value) {
    const size_t offset = address - kLow;
    bytes[offset] = static_cast<uint8_t>(value >> 24);
    bytes[offset + 1] = static_cast<uint8_t>(value >> 16);
    bytes[offset + 2] = static_cast<uint8_t>(value >> 8);
    bytes[offset + 3] = static_cast<uint8_t>(value);
  }
  // `capacity` bounds the output, as kMaxChainFrames + 1 does in the reporter.
  std::vector<uint32_t> Walk(uint32_t r1, uint32_t lr,
                             size_t capacity = rex::detail::kMaxChainFrames + 1) const {
    std::vector<uint32_t> out(capacity);
    out.resize(WalkGuestCallChain(bytes, kLow, r1, lr, out));
    return out;
  }
};

// Three frames: the thread sits in A (sp 0x100), called from B (sp 0x200),
// called from C (sp 0x300), whose own back chain ends in zero.
FakeStack ThreeFrameStack() {
  FakeStack stack;
  stack.Put(kLow + 0x100, kLow + 0x200);
  stack.Put(kLow + 0x1F8, 0x82001000);  // LR saved by A, in B's frame
  stack.Put(kLow + 0x200, kLow + 0x300);
  stack.Put(kLow + 0x2F8, 0x82002000);  // LR saved by B, in C's frame
  stack.Put(kLow + 0x300, 0);
  return stack;
}

}  // namespace

TEST_CASE("hang walker emits lr then the saved return addresses", "[hang_report]") {
  const auto chain = ThreeFrameStack().Walk(kLow + 0x100, 0x82000500);
  REQUIRE(chain == std::vector<uint32_t>{0x82000500, 0x82001000, 0x82002000});
}

TEST_CASE("hang walker stops at a null back chain", "[hang_report]") {
  FakeStack stack;
  stack.Put(kLow + 0x100, 0);
  REQUIRE(stack.Walk(kLow + 0x100, 0x82000500) == std::vector<uint32_t>{0x82000500});
}

TEST_CASE("hang walker rejects non-increasing back chains", "[hang_report]") {
  FakeStack stack;
  stack.Put(kLow + 0x100, kLow + 0x100);
  stack.Put(kLow + 0x200, kLow + 0x100);
  REQUIRE(stack.Walk(kLow + 0x100, 0).empty());
  REQUIRE(stack.Walk(kLow + 0x200, 0).empty());
}

TEST_CASE("hang walker rejects links outside the stack", "[hang_report]") {
  FakeStack stack;
  stack.Put(kLow + 0x100, kLow + kSize + 0x10);
  REQUIRE(stack.Walk(kLow + 0x100, 0x82000500) == std::vector<uint32_t>{0x82000500});
  stack.Put(kLow + 0x100, kLow + 4);
  REQUIRE(stack.Walk(kLow + 0x100, 0x82000500) == std::vector<uint32_t>{0x82000500});
}

TEST_CASE("hang walker rejects an r1 outside the stack or misaligned", "[hang_report]") {
  const FakeStack stack = ThreeFrameStack();
  REQUIRE(stack.Walk(kLow - 0x10, 0x82000500) == std::vector<uint32_t>{0x82000500});
  REQUIRE(stack.Walk(kLow + kSize, 0x82000500) == std::vector<uint32_t>{0x82000500});
  REQUIRE(stack.Walk(kLow + 0x102, 0x82000500) == std::vector<uint32_t>{0x82000500});
}

TEST_CASE("hang walker accepts a link at the stack base", "[hang_report]") {
  FakeStack stack;
  stack.Put(kLow + 0x100, kLow + kSize);
  stack.Put(kLow + kSize - 8, 0x82003000);
  REQUIRE(stack.Walk(kLow + 0x100, 0) == std::vector<uint32_t>{0x82003000});
}

TEST_CASE("hang walker stops at the frame limit", "[hang_report]") {
  FakeStack stack;
  for (uint32_t sp = 0x100; sp < 0x800; sp += 0x20) {
    stack.Put(kLow + sp, kLow + sp + 0x20);
    stack.Put(kLow + sp + 0x18, 0x82004000 + sp);
  }
  REQUIRE(stack.Walk(kLow + 0x100, 0x82000500, 6).size() == 6);
  REQUIRE(stack.Walk(kLow + 0x100, 0x82000500).size() == 1 + rex::detail::kMaxChainFrames);
}

TEST_CASE("hang symbolizer names the nearest function at or below", "[hang_report]") {
  PPCFuncMapping table[] = {
      {0x82001000, reinterpret_cast<PPCFunc*>(1)},
      {0x82000100, reinterpret_cast<PPCFunc*>(1)},
      {0x82000500, nullptr},
      {0x82002000, reinterpret_cast<PPCFunc*>(1)},
      {0, nullptr},
      {0x82009000, reinterpret_cast<PPCFunc*>(1)},
  };
  const FunctionIndex index = FunctionIndex::FromMappings(table);
  REQUIRE(FormatGuestAddress(index, 0x82001000) == "0x82001000(sub_82001000+0x0)");
  REQUIRE(FormatGuestAddress(index, 0x82001ABC) == "0x82001ABC(sub_82001000+0xABC)");
  REQUIRE(FormatGuestAddress(index, 0x82000104) == "0x82000104(sub_82000100+0x4)");
  REQUIRE(FormatGuestAddress(index, 0x82002010) == "0x82002010(sub_82002000+0x10)");
}

TEST_CASE("hang symbolizer prints raw addresses it cannot place", "[hang_report]") {
  PPCFuncMapping table[] = {{0x82001000, reinterpret_cast<PPCFunc*>(1)}, {0, nullptr}};
  const FunctionIndex index = FunctionIndex::FromMappings(table);
  REQUIRE(FormatGuestAddress(index, 0x82000FFC) == "0x82000FFC");
  REQUIRE(FormatGuestAddress(index, 0x83000000) == "0x83000000");
  REQUIRE(FormatGuestAddress(FunctionIndex{}, 0x82001000) == "0x82001000");
}

TEST_CASE("stall tracker reports once per stall and then clears", "[hang_report]") {
  StallTracker tracker;
  const auto start = std::chrono::steady_clock::time_point{} + 1000s;
  REQUIRE(tracker.Update(5, start, 15s).event == StallTracker::Event::kNone);
  REQUIRE(tracker.Update(6, start + 1s, 15s).event == StallTracker::Event::kNone);
  REQUIRE(tracker.Update(6, start + 15s, 15s).event == StallTracker::Event::kNone);

  const auto stalled = tracker.Update(6, start + 16s, 15s);
  REQUIRE(stalled.event == StallTracker::Event::kStalled);
  REQUIRE(stalled.stalled == 15s);

  REQUIRE(tracker.Update(6, start + 17s, 15s).event == StallTracker::Event::kNone);
  REQUIRE(tracker.Update(6, start + 60s, 15s).event == StallTracker::Event::kNone);

  const auto cleared = tracker.Update(7, start + 61s, 15s);
  REQUIRE(cleared.event == StallTracker::Event::kCleared);
  REQUIRE(cleared.stalled == 60s);
  REQUIRE(tracker.Update(7, start + 62s, 15s).event == StallTracker::Event::kNone);
}

TEST_CASE("stall tracker reports a second stall after recovery", "[hang_report]") {
  StallTracker tracker;
  const auto start = std::chrono::steady_clock::time_point{} + 1000s;
  tracker.Update(1, start, 10s);
  REQUIRE(tracker.Update(1, start + 10s, 10s).event == StallTracker::Event::kStalled);
  REQUIRE(tracker.Update(2, start + 11s, 10s).event == StallTracker::Event::kCleared);
  REQUIRE(tracker.Update(2, start + 20s, 10s).event == StallTracker::Event::kNone);
  REQUIRE(tracker.Update(2, start + 21s, 10s).event == StallTracker::Event::kStalled);
}

TEST_CASE("stall tracker never reports with a zero threshold", "[hang_report]") {
  StallTracker tracker;
  const auto start = std::chrono::steady_clock::time_point{} + 1000s;
  tracker.Update(1, start, 0s);
  REQUIRE(tracker.Update(1, start + 3600s, 0s).event == StallTracker::Event::kNone);
}

TEST_CASE("stall tracker does not clear after the threshold is set to zero", "[hang_report]") {
  StallTracker tracker;
  const auto start = std::chrono::steady_clock::time_point{} + 1000s;
  tracker.Update(1, start, 10s);
  REQUIRE(tracker.Update(1, start + 10s, 10s).event == StallTracker::Event::kStalled);
  REQUIRE(tracker.Update(1, start + 11s, 0s).event == StallTracker::Event::kNone);
  REQUIRE(tracker.Update(2, start + 12s, 0s).event == StallTracker::Event::kNone);
  REQUIRE(tracker.Update(2, start + 13s, 10s).event == StallTracker::Event::kNone);
}

TEST_CASE("stall tracker does not clear when frames move as the threshold drops to zero",
          "[hang_report]") {
  StallTracker tracker;
  const auto start = std::chrono::steady_clock::time_point{} + 1000s;
  tracker.Update(1, start, 10s);
  REQUIRE(tracker.Update(1, start + 10s, 10s).event == StallTracker::Event::kStalled);
  REQUIRE(tracker.Update(2, start + 11s, 0s).event == StallTracker::Event::kNone);
  REQUIRE(tracker.Update(2, start + 30s, 10s).event == StallTracker::Event::kStalled);
}
