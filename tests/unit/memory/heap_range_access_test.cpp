/**
 * @file        heap_range_access_test.cpp
 * @brief       Lock-free heap range access query against the locked query
 *
 * @copyright   Copyright (c) 2026 Tom Clay
 * @license     BSD 3-Clause License
 */

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdint>
#include <thread>

#include <rex/system/xmemory.h>

#include "test_memory.h"

namespace {

using rex::memory::BaseHeap;
using rex::memory::PageAccess;
using rex::testing::GetTestMemory;

constexpr uint32_t kPage = 4096;
constexpr uint32_t kAllocType =
    rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit;
constexpr uint32_t kRW = rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite;
constexpr uint32_t kRO = rex::memory::kMemoryProtectRead;

class WindowHeap : public rex::memory::VirtualHeap {
 public:
  void Init() {
    Initialize(&GetTestMemory(), nullptr, rex::memory::HeapType::kGuestVirtual, 0x10000000,
               16 * kPage, kPage);
  }

  void Poke(uint32_t page, uint32_t protect) {
    PageTableWrite write(*this);
    rex::memory::PageEntry entry;
    entry.qword = 0;
    entry.current_protect = protect;
    entry.state = rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit;
    std::atomic_ref<uint64_t>(page_table_[page].qword).store(entry.qword);
  }

  class Window {
   public:
    explicit Window(WindowHeap& heap) : write_(heap) {}

   private:
    PageTableWrite write_;
  };
};

BaseHeap* TestHeap() {
  auto* heap = const_cast<BaseHeap*>(GetTestMemory().LookupHeap(0x10000000));
  REQUIRE(heap != nullptr);
  return heap;
}

void CheckAgree(BaseHeap* heap, uint32_t low, uint32_t high, PageAccess expected) {
  PageAccess fast = PageAccess::kNoAccess;
  REQUIRE(heap->TryQueryRangeAccessLockFree(low, high, &fast));
  CHECK(fast == expected);
  CHECK(heap->QueryRangeAccessLocked(low, high) == expected);
  CHECK(heap->QueryRangeAccess(low, high) == expected);
}

struct ThreadJoiner {
  std::thread thread;
  std::atomic<bool>* stop;
  ~ThreadJoiner() {
    stop->store(true);
    if (thread.joinable()) {
      thread.join();
    }
  }
};

}  // namespace

TEST_CASE("Lock-free range access matches the locked query", "[memory][heap][range_access]") {
  BaseHeap* heap = TestHeap();
  uint32_t addr = 0;
  REQUIRE(heap->Alloc(3 * kPage, kPage, kAllocType, kRW, false, &addr));
  const uint32_t end = addr + 3 * kPage - 1;

  CheckAgree(heap, addr, end, PageAccess::kReadWrite);

  REQUIRE(heap->Protect(addr + kPage, kPage, kRO));
  CheckAgree(heap, addr, end, PageAccess::kReadOnly);
  CheckAgree(heap, addr, addr + kPage - 1, PageAccess::kReadWrite);
  CheckAgree(heap, addr + kPage, addr + kPage, PageAccess::kReadOnly);

  REQUIRE(heap->Protect(addr, 3 * kPage, rex::memory::kMemoryProtectNoAccess));
  CheckAgree(heap, addr, end, PageAccess::kNoAccess);

  REQUIRE(heap->Protect(addr, 3 * kPage, kRW));
  CHECK(heap->Decommit(addr, kPage));
  // Decommit leaves current_protect alone.
  CheckAgree(heap, addr, end, PageAccess::kReadWrite);

  CheckAgree(heap, end, addr, PageAccess::kNoAccess);
  CheckAgree(heap, heap->heap_base() - 1, addr, PageAccess::kNoAccess);

  REQUIRE(heap->Release(addr));
  CheckAgree(heap, addr, end, PageAccess::kNoAccess);
}

TEST_CASE("Range access falls back while a page table write is open",
          "[memory][heap][range_access]") {
  WindowHeap heap;
  heap.Init();
  heap.Poke(0, kRW);
  heap.Poke(1, kRO);
  const uint64_t start_sequence = heap.page_table_sequence();
  REQUIRE((start_sequence & 1) == 0);
  const uint32_t low = heap.heap_base();
  const uint32_t high = low + 2 * kPage - 1;

  {
    WindowHeap::Window outer(heap);
    CHECK((heap.page_table_sequence() & 1) == 1);
    {
      WindowHeap::Window inner(heap);
      CHECK((heap.page_table_sequence() & 1) == 1);
    }
    CHECK((heap.page_table_sequence() & 1) == 1);

    PageAccess access = PageAccess::kNoAccess;
    CHECK_FALSE(heap.TryQueryRangeAccessLockFree(low, high, &access));
    CHECK(heap.QueryRangeAccess(low, high) == PageAccess::kReadOnly);
  }

  CHECK(heap.page_table_sequence() == start_sequence + 2);
  CheckAgree(&heap, low, high, PageAccess::kReadOnly);
  CheckAgree(&heap, low, low + kPage - 1, PageAccess::kReadWrite);
}

TEST_CASE("Mutators move the sequence by an even step", "[memory][heap][range_access]") {
  BaseHeap* heap = TestHeap();
  uint32_t addr = 0;
  const uint64_t s0 = heap->page_table_sequence();
  REQUIRE(heap->Alloc(kPage, kPage, kAllocType, kRW, false, &addr));
  const uint64_t s1 = heap->page_table_sequence();
  REQUIRE(heap->Protect(addr, kPage, kRO));
  const uint64_t s2 = heap->page_table_sequence();
  REQUIRE(heap->Decommit(addr, kPage));
  const uint64_t s3 = heap->page_table_sequence();
  REQUIRE(heap->Release(addr));
  const uint64_t s4 = heap->page_table_sequence();

  for (uint64_t s : {s0, s1, s2, s3, s4}) {
    CHECK((s & 1) == 0);
  }
  CHECK(s1 > s0);
  CHECK(s2 > s1);
  CHECK(s3 > s2);
  CHECK(s4 > s3);
}

TEST_CASE("Concurrent range access sees only the two alternating states",
          "[memory][heap][range_access]") {
  BaseHeap* heap = TestHeap();
  uint32_t addr = 0;
  REQUIRE(heap->Alloc(4 * kPage, kPage, kAllocType, kRW, false, &addr));
  const uint32_t first_page = addr;
  const uint32_t last_page = addr + 3 * kPage;
  const uint32_t end = addr + 4 * kPage - 1;
  const uint64_t start_sequence = heap->page_table_sequence();

  constexpr uint32_t kMutationCeiling = 300'000;
  constexpr uint64_t kQueriesAfterNeeded = 1000;
  constexpr uint64_t kPairChecksNeeded = 100;
  constexpr uint64_t kWaitCap = 50'000'000;
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> mutations_done{0};
  std::atomic<uint64_t> queries_before{0};
  std::atomic<uint64_t> queries_after{0};
  std::atomic<uint64_t> pair_checks{0};
  std::atomic<uint64_t> pair_mismatches{0};
  std::atomic<uint64_t> bad_values{0};
  std::atomic<uint64_t> backwards{0};

  bool mutator_ok = true;
  bool saw_before = false;
  bool enough = false;
  {
    ThreadJoiner reader{
        std::thread([&] {
          uint64_t last_sequence = start_sequence;
          while (!stop.load()) {
            const uint64_t done_before = mutations_done.load();
            PageAccess access = PageAccess::kNoAccess;
            if (!heap->TryQueryRangeAccessLockFree(addr, end, &access)) {
              access = heap->QueryRangeAccessLocked(addr, end);
            }
            if (access != PageAccess::kReadWrite && access != PageAccess::kReadOnly) {
              bad_values.fetch_add(1);
            }

            // One Protect writes all pages, so two single-page
            // answers bracketed by one even, unchanged sequence
            // came from the same instant and must be equal.
            const uint64_t seq_before = heap->page_table_sequence();
            PageAccess first = PageAccess::kNoAccess;
            PageAccess last = PageAccess::kNoAccess;
            const bool got_first =
                heap->TryQueryRangeAccessLockFree(first_page, first_page, &first);
            const bool got_last = heap->TryQueryRangeAccessLockFree(last_page, last_page, &last);
            const uint64_t seq_after = heap->page_table_sequence();
            if (got_first && got_last && (seq_before & 1) == 0 && seq_before == seq_after) {
              pair_checks.fetch_add(1);
              if (first != last) {
                pair_mismatches.fetch_add(1);
              }
            }

            if (seq_after < last_sequence) {
              backwards.fetch_add(1);
            }
            last_sequence = seq_after;
            if (done_before >= 1) {
              queries_after.fetch_add(1);
            } else if (mutations_done.load() == 0) {
              queries_before.fetch_add(1);
            }
          }
        }),
        &stop};

    for (uint64_t waits = 0; waits < kWaitCap && queries_before.load() == 0; ++waits) {
      std::this_thread::yield();
    }
    saw_before = queries_before.load() >= 1;
    if (saw_before) {
      for (uint32_t i = 0; i < kMutationCeiling; ++i) {
        mutator_ok &= heap->Protect(addr, 4 * kPage, (i & 1) ? kRW : kRO);
        mutations_done.fetch_add(1);
        if (queries_after.load() >= kQueriesAfterNeeded &&
            pair_checks.load() >= kPairChecksNeeded) {
          enough = true;
          break;
        }
        // Without this a descheduled reader lets the ceiling run out first.
        std::this_thread::yield();
      }
    }
    mutator_ok &= heap->Protect(addr, 4 * kPage, kRW);
    stop.store(true);
    reader.thread.join();
  }

  REQUIRE(saw_before);
  REQUIRE(enough);
  REQUIRE(mutator_ok);
  CHECK(bad_values.load() == 0);
  CHECK(pair_mismatches.load() == 0);
  CHECK(backwards.load() == 0);
  const uint64_t end_sequence = heap->page_table_sequence();
  CHECK((end_sequence & 1) == 0);
  CHECK(end_sequence - start_sequence >= 2 * mutations_done.load());

  CheckAgree(heap, addr, end, PageAccess::kReadWrite);
  REQUIRE(heap->Release(addr));
}
