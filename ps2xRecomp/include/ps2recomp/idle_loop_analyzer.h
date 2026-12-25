#ifndef PS2RECOMP_IDLE_LOOP_ANALYZER_H
#define PS2RECOMP_IDLE_LOOP_ANALYZER_H

#include "ps2recomp/control_flow_analyzer.h"
#include "ps2recomp/types.h"

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ps2recomp
{
    // Backward branches of loops that only wait: `while (flag == 0) ;` with the
    // flag in main memory, set by an interrupt handler. Such a loop stores
    // nothing, loads from main memory only (a hardware register can change by
    // being read, or with time), and uses no value from the round before. Until
    // the next checkpoint, where interrupts run, every round is the same, so the
    // generated code goes there at once.
    //
    // With each branch, the loads whose address comes from a register the loop
    // does not change: the generated code has to see that they are in main memory.
    using IdleLoops = std::unordered_map<uint32_t, std::vector<IdleLoopLoad>>;
    IdleLoops findIdleLoopBranches(const std::vector<Instruction> &instructions, const std::unordered_set<uint32_t> &entryPoints);
}

#endif // PS2RECOMP_IDLE_LOOP_ANALYZER_H
