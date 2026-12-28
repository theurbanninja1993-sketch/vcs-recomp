#ifndef PS2RECOMP_CONTROL_FLOW_UTILS_H
#define PS2RECOMP_CONTROL_FLOW_UTILS_H

#include "ps2recomp/instructions.h"

#include <cstdint>

namespace ps2recomp
{
    inline uint32_t buildAbsoluteJumpTarget(uint32_t address, uint32_t target) noexcept
    {
        return ((address + 4u) & 0xF0000000u) | (target << 2);
    }

    // Where a J, JAL or conditional branch goes; false for anything else.
    inline bool staticBranchTarget(const Instruction &inst, uint32_t &target) noexcept
    {
        if (inst.opcode == OPCODE_J || inst.opcode == OPCODE_JAL)
        {
            target = buildAbsoluteJumpTarget(inst.address, inst.target);
            return true;
        }
        if (!inst.isBranch || inst.opcode == OPCODE_SPECIAL)
        {
            return false;
        }
        target = inst.address + 4u + (static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(inst.simmediate))) << 2);
        return true;
    }

    inline bool isGuestNop(const Instruction &inst) noexcept
    {
        const bool sllZero =
            inst.opcode == OPCODE_SPECIAL &&
            inst.function == SPECIAL_SLL &&
            inst.rd == 0u &&
            inst.rt == 0u &&
            inst.sa == 0u;

        // Some tests and decoded streams represent a no-op as addiu $zero, $zero, 0.
        const bool addiuZero =
            inst.opcode == OPCODE_ADDIU &&
            inst.rs == 0u &&
            inst.rt == 0u &&
            static_cast<int16_t>(inst.simmediate) == 0;

        return sllZero || addiuZero;
    }
}

#endif // PS2RECOMP_CONTROL_FLOW_UTILS_H
