#include "ps2recomp/idle_loop_analyzer.h"

#include "ps2recomp/gif_dma_kick_analyzer.h"
#include "ps2recomp/instructions.h"

#include <optional>
#include <utility>

namespace ps2recomp
{
    namespace
    {
        constexpr int32_t kMaxLoopInstructions = 16;
        constexpr uint32_t kMainMemoryBytes = 32u * 1024u * 1024u;

        bool comparesRegisters(const Instruction &branch)
        {
            switch (branch.opcode)
            {
            case OPCODE_BEQ:
            case OPCODE_BEQL:
            case OPCODE_BNE:
            case OPCODE_BNEL:
            case OPCODE_BLEZ:
            case OPCODE_BLEZL:
            case OPCODE_BGTZ:
            case OPCODE_BGTZL:
                return true;
            case OPCODE_REGIMM:
                return branch.rt == REGIMM_BLTZ || branch.rt == REGIMM_BLTZL || branch.rt == REGIMM_BGEZ || branch.rt == REGIMM_BGEZL;
            default:
                return false;
            }
        }

        // What an instruction reads and writes; none for one that may do more.
        struct RegisterUse
        {
            uint32_t reads = 0u; // bit per register
            uint32_t written = 0u;
            bool load = false;
        };
        std::optional<RegisterUse> registerUse(const Instruction &inst)
        {
            const uint32_t rs = 1u << inst.rs, rt = 1u << inst.rt;
            switch (inst.opcode)
            {
            case OPCODE_LUI:
                return RegisterUse{0u, inst.rt, false};
            case OPCODE_ADDIU:
            case OPCODE_DADDIU:
            case OPCODE_SLTI:
            case OPCODE_SLTIU:
            case OPCODE_ANDI:
            case OPCODE_ORI:
            case OPCODE_XORI:
                return RegisterUse{rs, inst.rt, false};
            case OPCODE_LB:
            case OPCODE_LBU:
            case OPCODE_LH:
            case OPCODE_LHU:
            case OPCODE_LW:
            case OPCODE_LWU:
            case OPCODE_LD:
                return RegisterUse{rs, inst.rt, true};
            case OPCODE_SPECIAL:
                switch (inst.function)
                {
                case SPECIAL_SLL:
                case SPECIAL_SRL:
                case SPECIAL_SRA:
                    return RegisterUse{rt, inst.rd, false};
                case SPECIAL_ADDU:
                case SPECIAL_SUBU:
                case SPECIAL_DADDU:
                case SPECIAL_AND:
                case SPECIAL_OR:
                case SPECIAL_XOR:
                case SPECIAL_NOR:
                case SPECIAL_SLT:
                case SPECIAL_SLTU:
                    return RegisterUse{rs | rt, inst.rd, false};
                default:
                    return std::nullopt;
                }
            default:
                return std::nullopt;
            }
        }

        // `loads`: those whose address only the running code knows.
        bool isIdleLoop(const std::vector<Instruction> &instructions, size_t start, size_t branch, std::vector<IdleLoopLoad> &loads)
        {
            // Registers written in the loop, and those of them read before that.
            uint32_t written = 0u, readFirst = 0u, bases = 0u;
            ConstantRegisterState constants;
            const auto step = [&](const Instruction &inst)
            {
                const std::optional<RegisterUse> use = registerUse(inst);
                if (!use)
                    return false;
                if (use->load)
                {
                    const MemoryAccessHint hint = resolveMemoryAccessHint(inst, constants);
                    if (inst.isMmio || (hint.hasAddress && hint.address >= kMainMemoryBytes))
                        return false;
                    if (!hint.hasAddress)
                    {
                        loads.push_back({inst.rs, inst.simmediate});
                        bases |= 1u << inst.rs;
                    }
                }
                readFirst |= use->reads & ~written;
                written |= 1u << use->written;
                updateConstantRegisters(inst, constants);
                return true;
            };
            for (size_t i = start; i < branch; ++i)
                if (!step(instructions[i]))
                    return false;
            const Instruction &last = instructions[branch];
            const bool usesRt = last.opcode != OPCODE_REGIMM;
            readFirst |= ((1u << last.rs) | (usesRt ? 1u << last.rt : 0u)) & ~written;
            if (!step(instructions[branch + 1u]))
                return false;
            return ((readFirst | bases) & written & ~1u) == 0u; // $zero stays 0
        }
    }

    IdleLoops findIdleLoopBranches(const std::vector<Instruction> &instructions, const std::unordered_set<uint32_t> &entryPoints)
    {
        IdleLoops found;
        for (size_t branch = 0; branch + 1u < instructions.size(); ++branch)
        {
            const Instruction &inst = instructions[branch];
            if (!inst.hasDelaySlot || !comparesRegisters(inst) || instructions[branch + 1u].address != inst.address + 4u)
                continue;
            const int32_t offset = static_cast<int16_t>(inst.simmediate) + 1; // in instructions, from the branch
            if (offset > 0 || -offset > kMaxLoopInstructions || static_cast<size_t>(-offset) > branch)
                continue;
            const size_t start = branch - static_cast<size_t>(-offset);
            if (instructions[start].address != inst.address + static_cast<uint32_t>(offset * 4))
                continue;
            // Entered in the middle, the first round would be a different one.
            bool enteredInside = entryPoints.contains(inst.address + 4u);
            for (size_t i = start + 1u; i <= branch; ++i)
                enteredInside = enteredInside || entryPoints.contains(instructions[i].address);
            std::vector<IdleLoopLoad> loads;
            if (!enteredInside && isIdleLoop(instructions, start, branch, loads))
                found.emplace(inst.address, std::move(loads));
        }
        return found;
    }
}
