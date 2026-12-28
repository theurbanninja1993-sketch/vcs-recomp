#include "ps2recomp/Emitters/function_table_emitter.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/ps2_recompiler.h"
#include "ps2recomp/recompiler_reporter.h"
#include "ps2recomp/types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ps2recomp
{
    FunctionTableEmitter::FunctionTableEmitter(CodeGenerator &codeGenerator)
        : m_codeGenerator(codeGenerator)
    {
    }

    std::string FunctionTableEmitter::emit(const std::vector<Function> &functions, const std::map<uint32_t, std::string> &stubs)
    {
        (void)stubs;

        CodeGenerator &cg = m_codeGenerator;
        std::vector<std::pair<uint32_t, std::string>> entries;
        std::unordered_set<uint32_t> registeredAddresses;

        auto addEntry = [&](uint32_t address, const std::string &name)
        {
            if (name.empty())
            {
                return;
            }
            if ((address & 3u) != 0u)
            {
                std::ostringstream oss;
                oss << "Unaligned function table entry for " << name << " at 0x" << std::hex << address;

                if (cg.m_reporter)
                {
                    cg.m_reporter->errorAt("function-table", name, address, oss.str());
                }

                throw std::runtime_error(oss.str());
            }
            if (!registeredAddresses.insert(address).second)
            {
                return;
            }
            entries.emplace_back(address, name);
        };

        std::vector<std::pair<uint32_t, std::string>> normalFunctions;
        std::vector<std::pair<uint32_t, std::string>> stubFunctions;
        std::vector<std::pair<uint32_t, std::string>> systemCallFunctions;
        std::vector<std::pair<uint32_t, std::string>> libraryFunctions;

        for (const auto &function : functions)
        {
            if (!function.isRecompiled && !function.isStub && !function.isSkipped)
                continue;

            std::string generatedName = cg.getFunctionName(function.start);

            if (function.isSkipped)
            {
                libraryFunctions.emplace_back(function.start, generatedName);
            }
            else if (function.isStub)
            {
                const auto target = PS2Recompiler::resolveStubTarget(function.name);
                if (target == StubTarget::Syscall)
                {
                    systemCallFunctions.emplace_back(function.start, generatedName);
                }
                else
                {
                    stubFunctions.emplace_back(function.start, generatedName);
                }
            }
            else
            {
                normalFunctions.emplace_back(function.start, generatedName);
            }
        }

        if (cg.m_bootstrapInfo.valid)
        {
            std::string entryTarget = cg.m_bootstrapInfo.entryName;
            if (entryTarget.empty())
            {
                entryTarget = cg.getFunctionName(cg.m_bootstrapInfo.entry);
            }
            if (entryTarget.empty())
            {
                throw std::runtime_error("No entry function name available for registration.");
            }
            addEntry(cg.m_bootstrapInfo.entry, entryTarget);
        }

        for (const auto &[address, name] : normalFunctions)
        {
            addEntry(address, name);
        }

        for (const auto &[ownerStart, targets] : cg.m_resumeEntryTargetsByOwner)
        {
            const std::string ownerName = cg.getFunctionName(ownerStart);
            if (ownerName.empty())
            {
                continue;
            }

            for (uint32_t target : targets)
            {
                addEntry(target, ownerName);
            }
        }

        for (const auto &[address, name] : stubFunctions)
        {
            addEntry(address, name);
        }
        for (const auto &[address, name] : systemCallFunctions)
        {
            addEntry(address, name);
        }
        for (const auto &[address, name] : libraryFunctions)
        {
            addEntry(address, name);
        }

        std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b)
                  { return a.first < b.first; });

        uint32_t tableBase = 0u;
        uint32_t tableEnd = 0u;
        uint32_t slotCount = 0u;
        if (!entries.empty())
        {
            tableBase = entries.front().first & ~3u;
            tableEnd = (entries.back().first + 4u + 3u) & ~3u;
            slotCount = (tableEnd - tableBase) >> 2;
        }

        std::stringstream ss;
        ss << "#include \"ps2_runtime.h\"\n";
        ss << "#include <ps2_recompiled_functions.h>\n";
        ss << "#include \"ps2_stubs.h\"\n";
        ss << "#include <ps2_recompiled_stubs.h>\n";
        ss << "#include \"ps2_syscalls.h\"\n\n";

        ss << "extern const uint32_t g_ps2RecompiledFunctionTableBase = 0x" << std::hex << tableBase << "u;\n";
        ss << "extern const uint32_t g_ps2RecompiledFunctionTableEnd = 0x" << std::hex << tableEnd << "u;\n";
        ss << "extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = " << std::dec << slotCount << "u;\n";
        ss << "PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[" << std::dec << (slotCount == 0u ? 1u : slotCount) << "u] = {};\n\n";

        // One pointer per function for PS2Runtime::callGuest, side by side: the table
        // has a slot for every instruction address, so nearly every call would read a
        // cache line, and often a page, of its own.
        std::vector<std::pair<uint32_t, std::string>> callSlots;
        for (const auto &entry : entries)
        {
            if (cg.hasCallSlot(entry.first))
            {
                callSlots.push_back(entry);
            }
        }
        for (const auto &[address, name] : callSlots)
        {
            ss << "PS2Runtime::RecompiledFunction ps2_call_" << std::hex << address << std::dec << " = " << name << ";\n";
        }
        if (!callSlots.empty())
        {
            ss << "\n";
        }

        ss << "namespace {\n";
        if (!callSlots.empty())
        {
            ss << "const PS2Runtime::GuestCallSlot g_generatedCallSlots[] = {\n";
            for (const auto &[address, name] : callSlots)
            {
                ss << "    {0x" << std::hex << address << "u, &ps2_call_" << address << std::dec << "},\n";
            }
            ss << "};\n";
        }
        // A single constructor with hundreds of thousands of stores is very
        // expensive for host optimizers. Keep large tables as constant data;
        // adjacent resumable entries with the same wrapper share one range.
        // Small tables retain the simple form used by existing codegen tests.
        const bool useRanges = entries.size() > 1024u;
        if (useRanges)
        {
            ss << "struct GeneratedFunctionTableRange {\n";
            ss << "    uint32_t first;\n";
            ss << "    uint32_t end;\n";
            ss << "    PS2Runtime::RecompiledFunction function;\n";
            ss << "};\n";
            ss << "static const GeneratedFunctionTableRange g_generatedFunctionTableRanges[] = {\n";
            for (std::size_t i = 0; i < entries.size();)
            {
                const auto &[address, name] = entries[i];
                std::size_t next = i + 1;
                while (next < entries.size() &&
                       entries[next].first == entries[next - 1].first + 4u &&
                       entries[next].second == name)
                {
                    ++next;
                }
                const uint32_t first = (address - tableBase) >> 2;
                const uint32_t end = ((entries[next - 1].first - tableBase) >> 2) + 1u;
                ss << "    {" << std::dec << first << "u, " << end << "u, " << name
                   << "}, // 0x" << std::hex << address << "..0x" << entries[next - 1].first
                   << std::dec << "\n";
                i = next;
            }
            ss << "};\n";
        }
        ss << "struct GeneratedFunctionTableInitializer {\n";
        ss << "    GeneratedFunctionTableInitializer() {\n";
        if (useRanges)
        {
            ss << "        for (const auto &range : g_generatedFunctionTableRanges) {\n";
            ss << "            for (uint32_t slot = range.first; slot < range.end; ++slot) {\n";
            ss << "                g_ps2RecompiledFunctionTable[slot] = range.function;\n";
            ss << "            }\n";
            ss << "        }\n";
        }
        else
        {
            for (const auto &[address, name] : entries)
            {
                const uint32_t slot = (address - tableBase) >> 2;
                ss << "        g_ps2RecompiledFunctionTable[" << std::dec << slot << "] = " << name
                   << "; // 0x" << std::hex << address << std::dec << "\n";
            }
        }
        if (!callSlots.empty())
        {
            ss << "        PS2Runtime::setGuestCallSlots(g_generatedCallSlots, " << callSlots.size() << "u);\n";
        }
        ss << "    }\n";
        ss << "};\n";
        ss << "static const GeneratedFunctionTableInitializer g_generatedFunctionTableInitializer;\n";
        ss << "}\n";

        return ss.str();
    }
}
