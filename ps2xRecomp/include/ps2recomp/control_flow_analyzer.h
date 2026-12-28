#ifndef PS2RECOMP_CONTROL_FLOW_ANALYZER_H
#define PS2RECOMP_CONTROL_FLOW_ANALYZER_H

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ps2recomp
{
    struct Function;
    struct Instruction;
    struct Section;
    class RecompilerReporter;

    struct IdleLoopLoad
    {
        uint32_t base;   // register
        uint32_t offset; // sign-extended
    };

    struct ControlFlowAnalysisResult
    {
        std::unordered_set<uint32_t> entryPoints;
        std::unordered_set<uint32_t> externalEntryPoints;
        std::unordered_set<uint32_t> resumeEntryPoints;
        std::unordered_set<uint32_t> indirectFallbackEntryPoints;
        std::unordered_map<uint32_t, std::vector<uint32_t>> jumpTableTargets;
        std::unordered_map<uint32_t, std::vector<uint32_t>> externalJumpTableTargets; // the same tables' targets in other functions
        // Entry points that are the delay slot of the branch before them. The code
        // there tells a jump to the slot from running into the branch by ctx->pc.
        std::unordered_set<uint32_t> delaySlotEntryPoints;
        // Backward branches of loops that only wait for an interrupt (idle_loop_analyzer.h).
        std::unordered_map<uint32_t, std::vector<IdleLoopLoad>> idleLoopBranches;
    };

    class ControlFlowAnalyzer
    {
    public:
        ControlFlowAnalyzer(const std::vector<Section> &sections,
                            const std::unordered_map<uint32_t, std::vector<uint32_t>> &configuredJumpTableTargetsByAddress,
                            RecompilerReporter *reporter);

        ControlFlowAnalysisResult analyze(const Function &function,
                                          const std::vector<Instruction> &instructions,
                                          const std::vector<Function> *allFunctions = nullptr) const;

    private:
        const std::vector<Section> &m_sections;
        const std::unordered_map<uint32_t, std::vector<uint32_t>> &m_configJumpTableTargetsByAddress;
        RecompilerReporter *m_reporter = nullptr;
    };
}

#endif // PS2RECOMP_CONTROL_FLOW_ANALYZER_H
