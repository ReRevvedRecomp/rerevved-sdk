/**
 * @file        codegen/atomic_window_test.cpp
 * @brief       Tests for pure atomic interrupt-window detection
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <rex/codegen/config.h>
#include "codegen/atomic_window.h"

namespace fs = std::filesystem;
using namespace rex::codegen;

namespace {

constexpr uint32_t kBase = 0x82001000;

constexpr uint32_t kDisable = 0x7DA10164;          // mtmsrd r13,1
constexpr uint32_t kRestore = 0x7D210164;          // mtmsrd r9,1
constexpr uint32_t kLwarx = 0x7CA32028;            // lwarx r5,r3,r4
constexpr uint32_t kStwcx = 0x7CA3212D;            // stwcx. r5,r3,r4
constexpr uint32_t kLdarx = 0x7CA320A8;            // ldarx r5,r3,r4
constexpr uint32_t kStdcx = 0x7CA321AD;            // stdcx. r5,r3,r4
constexpr uint32_t kAddi = 0x38A50001;             // addi r5,r5,1
constexpr uint32_t kAdd = 0x7CC53A14;              // add r6,r5,r7
constexpr uint32_t kLwz = 0x80C30000;              // lwz r6,0(r3)
constexpr uint32_t kStw = 0x90A30000;              // stw r5,0(r3)
constexpr uint32_t kBl = 0x48000001;               // bl
constexpr uint32_t kBne = 0x40820008;              // bne +8
constexpr uint32_t kBlr = 0x4E800020;              // blr
constexpr uint32_t kStwcxOtherIndex = 0x7CA3312D;  // stwcx. r5,r3,r6
constexpr uint32_t kStwcxOtherBase = 0x7CA2212D;   // stwcx. r5,r2,r4
constexpr uint32_t kAddiBase = 0x38630004;         // addi r3,r3,4
constexpr uint32_t kAddiIndex = 0x38840004;        // addi r4,r4,4

// Instruction words as the image stores them: big-endian.
std::vector<uint32_t> Encode(std::initializer_list<uint32_t> words) {
  std::vector<uint32_t> out;
  for (uint32_t w : words) {
    out.push_back(((w & 0x000000FFu) << 24) | ((w & 0x0000FF00u) << 8) | ((w & 0x00FF0000u) >> 8) |
                  ((w & 0xFF000000u) >> 24));
  }
  return out;
}

std::optional<uint32_t> Find(std::initializer_list<uint32_t> words,
                             std::set<uint32_t> entries = {}) {
  auto code = Encode(words);
  return FindPureAtomicWindowEnd(code.data(), kBase, code.size(),
                                 [&](uint32_t addr) { return entries.count(addr) != 0; });
}

}  // namespace

TEST_CASE("Atomic window elision defaults to off", "[atomic_window]") {
  RecompilerConfig config;
  CHECK_FALSE(config.elideAtomicInterruptWindows);
}

TEST_CASE("Atomic window option is read from the project config", "[atomic_window]") {
  // Unique per run and under the working directory; only these two entries are removed.
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path dir = fs::current_path() / ("atomic_window_cfg_" + std::to_string(stamp));
  REQUIRE(fs::create_directory(dir));
  const fs::path path = dir / "config.toml";
  std::ofstream(path, std::ios::binary)
      << "file_path = \"game.xex\"\nelide_atomic_interrupt_windows = true\n";

  RecompilerConfig config;
  const bool loaded = config.Load(path.string());
  std::error_code ec;
  fs::remove(path, ec);
  fs::remove(dir, ec);

  REQUIRE(loaded);
  CHECK(config.elideAtomicInterruptWindows);
}

TEST_CASE("Pure lwarx/stwcx window is found", "[atomic_window]") {
  CHECK(Find({kDisable, kLwarx, kStwcx, kRestore, kBlr}) == kBase + 12);
  CHECK(Find({kDisable, kLwarx, kAddi, kAdd, kStwcx, kRestore}) == kBase + 20);
}

TEST_CASE("Pure ldarx/stdcx window is found", "[atomic_window]") {
  CHECK(Find({kDisable, kLdarx, kAddi, kStdcx, kRestore}) == kBase + 16);
}

TEST_CASE("Window with a memory access is not pure", "[atomic_window]") {
  CHECK_FALSE(Find({kDisable, kLwarx, kLwz, kStwcx, kRestore}));
  CHECK_FALSE(Find({kDisable, kLwarx, kStw, kStwcx, kRestore}));
}

TEST_CASE("Window with a call or branch is not pure", "[atomic_window]") {
  CHECK_FALSE(Find({kDisable, kLwarx, kBl, kStwcx, kRestore}));
  CHECK_FALSE(Find({kDisable, kLwarx, kBne, kStwcx, kRestore}));
}

TEST_CASE("Window with a second reservation is not pure", "[atomic_window]") {
  CHECK_FALSE(Find({kDisable, kLwarx, kLwarx, kStwcx, kRestore}));
  CHECK_FALSE(Find({kDisable, kLwarx, kStwcx, kStwcx, kRestore}));
}

TEST_CASE("Window with mismatched width or address is not pure", "[atomic_window]") {
  CHECK_FALSE(Find({kDisable, kLwarx, kStdcx, kRestore}));
  CHECK_FALSE(Find({kDisable, kLdarx, kStwcx, kRestore}));
  CHECK_FALSE(Find({kDisable, kLwarx, kStwcxOtherIndex, kRestore}));
  CHECK_FALSE(Find({kDisable, kLwarx, kStwcxOtherBase, kRestore}));
}

TEST_CASE("Window that rewrites an address register is not pure", "[atomic_window]") {
  CHECK_FALSE(Find({kDisable, kLwarx, kAddiBase, kStwcx, kRestore}));
  CHECK_FALSE(Find({kDisable, kLwarx, kAddiIndex, kStwcx, kRestore}));
}

TEST_CASE("Window without the exact shape is not pure", "[atomic_window]") {
  CHECK_FALSE(Find({kDisable, kAddi, kLwarx, kStwcx, kRestore}));
  CHECK_FALSE(Find({kDisable, kLwarx, kStwcx, kAddi, kRestore}));
  CHECK_FALSE(Find({kDisable, kLwarx, kStwcx, kBlr}));
  CHECK_FALSE(Find({kDisable, kLwarx, kStwcx}));
}

TEST_CASE("Entry point inside the window is not pure", "[atomic_window]") {
  CHECK_FALSE(Find({kDisable, kLwarx, kAddi, kStwcx, kRestore}, {kBase + 4}));
  CHECK_FALSE(Find({kDisable, kLwarx, kAddi, kStwcx, kRestore}, {kBase + 8}));
  CHECK_FALSE(Find({kDisable, kLwarx, kAddi, kStwcx, kRestore}, {kBase + 16}));
}

TEST_CASE("Entry points outside the window do not matter", "[atomic_window]") {
  CHECK(Find({kDisable, kLwarx, kStwcx, kRestore, kBlr}, {kBase, kBase + 16}) == kBase + 12);
}
