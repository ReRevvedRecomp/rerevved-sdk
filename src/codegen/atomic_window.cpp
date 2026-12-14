/**
 * @file        codegen/atomic_window.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "atomic_window.h"

#include "ppc/disasm.h"

#include <dis-asm.h>
#include <ppc-inst.h>

namespace rex::codegen {

namespace {

// Integer-register instructions that write only the GPR in operands[0] and touch no memory or
// state beyond per-thread CR/XER.
bool WritesOnlyGprInOperand0(int id) {
  switch (id) {
    case PPC_INST_ADD:
    case PPC_INST_ADDI:
    case PPC_INST_ADDIS:
    case PPC_INST_LI:
    case PPC_INST_LIS:
    case PPC_INST_SUB:
    case PPC_INST_SUBF:
    case PPC_INST_NEG:
    case PPC_INST_AND:
    case PPC_INST_OR:
    case PPC_INST_XOR:
    case PPC_INST_ANDC:
    case PPC_INST_ORC:
    case PPC_INST_NOR:
    case PPC_INST_NAND:
    case PPC_INST_EQV:
    case PPC_INST_NOT:
    case PPC_INST_MR:
    case PPC_INST_ORI:
    case PPC_INST_ORIS:
    case PPC_INST_XORI:
    case PPC_INST_XORIS:
    case PPC_INST_ANDI:
    case PPC_INST_ANDIS:
    case PPC_INST_RLWINM:
    case PPC_INST_RLWNM:
    case PPC_INST_RLWIMI:
    case PPC_INST_CLRLWI:
    case PPC_INST_ROTLWI:
    case PPC_INST_SLW:
    case PPC_INST_SRW:
    case PPC_INST_CNTLZW:
    case PPC_INST_EXTSB:
    case PPC_INST_EXTSH:
    case PPC_INST_EXTSW:
      return true;
    default:
      return false;
  }
}

bool IsInterruptRestoreMsr(const ppc_insn& insn) {
  return insn.opcode != nullptr && insn.opcode->id == PPC_INST_MTMSRD && insn.operands[0] != 13;
}

}  // namespace

bool IsInterruptDisableMsr(const ppc_insn& insn) {
  return insn.opcode != nullptr && insn.opcode->id == PPC_INST_MTMSRD && insn.operands[0] == 13;
}

std::optional<uint32_t> FindPureAtomicWindowEnd(
    const void* code, uint32_t startAddress, size_t wordCount,
    const std::function<bool(uint32_t address)>& isEntryPoint) {
  if (wordCount < 4)
    return std::nullopt;

  const auto* words = static_cast<const uint32_t*>(code);
  ppc_insn insn;

  auto decode = [&](size_t index) {
    insn = {};
    ppc::Disassemble(words + index, startAddress + index * 4, insn);
    return insn.opcode != nullptr;
  };

  if (!decode(1))
    return std::nullopt;
  const int loadId = insn.opcode->id;
  if (loadId != PPC_INST_LWARX && loadId != PPC_INST_LDARX)
    return std::nullopt;
  const uint32_t loadDest = insn.operands[0];
  const uint32_t baseReg = insn.operands[1];  // 0 means no base register
  const uint32_t indexReg = insn.operands[2];
  const int storeId = loadId == PPC_INST_LWARX ? PPC_INST_STWCX : PPC_INST_STDCX;

  bool addressWritten = (baseReg != 0 && loadDest == baseReg) || loadDest == indexReg;

  size_t index = 2;
  for (; index < wordCount; ++index) {
    if (!decode(index))
      return std::nullopt;
    const int id = insn.opcode->id;
    if (id == storeId)
      break;
    if (!WritesOnlyGprInOperand0(id))
      return std::nullopt;
    const uint32_t dest = insn.operands[0];
    if ((baseReg != 0 && dest == baseReg) || dest == indexReg)
      addressWritten = true;
  }
  if (index >= wordCount || addressWritten)
    return std::nullopt;

  if (insn.operands[1] != baseReg || insn.operands[2] != indexReg)
    return std::nullopt;

  const size_t restoreIndex = index + 1;
  if (restoreIndex >= wordCount || !decode(restoreIndex) || !IsInterruptRestoreMsr(insn))
    return std::nullopt;

  for (size_t i = 1; i <= restoreIndex; ++i) {
    if (isEntryPoint(startAddress + static_cast<uint32_t>(i * 4)))
      return std::nullopt;
  }

  return startAddress + static_cast<uint32_t>(restoreIndex * 4);
}

}  // namespace rex::codegen
