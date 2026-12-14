/**
 * @file        codegen/atomic_window.h
 * @brief       Detection of interrupt-disabled windows that hold only an atomic pair
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>

struct ppc_insn;

namespace rex::codegen {

bool IsInterruptDisableMsr(const ppc_insn& insn);

/// Finds the restore of a pure atomic window: disable, lwarx/ldarx, register-only integer
/// arithmetic, same-width stwcx./stdcx. on unchanged address registers, restore. isEntryPoint
/// reports non-fall-through entries for each address after the disable. Returns nullopt if impure.
std::optional<uint32_t> FindPureAtomicWindowEnd(
    const void* code, uint32_t startAddress, size_t wordCount,
    const std::function<bool(uint32_t address)>& isEntryPoint);

}  // namespace rex::codegen
