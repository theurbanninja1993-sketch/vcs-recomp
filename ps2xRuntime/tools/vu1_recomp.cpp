// VU1 microprogram recompiler: translates the programs found in VU1 captures
// (PS2X_VU1_CAPTURE, see tools/vu1_replay.cpp) to C++ functions that run on
// VU1Interpreter's state (src/lib/vu/ps2_vu1_jit.h), plus a registry keyed by
// ps2Vu1ProgramKey.
//
// usage: vu1_recomp <out.cpp> <capture.bin>...
//
// Every pair is decoded with the interpreter's own decoder, so stalls,
// latencies and write tracking match it exactly. Programs using features the
// generator doesn't model (D/T halt bits, branches or E-bits in delay slots,
// reserved instructions) are skipped and stay interpreted.
#define private public // markVU1CodeModified() is a private PS2Memory helper
#include "runtime/ps2_memory.h"
#undef private
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_vu1.h"
#include "../src/lib/vu/ps2_vu1_jit.h"
#include "../src/lib/vu/ps2_vu1_detail.h"
#include "ps2_runtime.h"

#include <cstdio>
#include <algorithm>
#include <memory>
#include <iterator>
#include <fstream>
#include <filesystem>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

const uint32_t g_ps2RecompiledFunctionTableBase = 0;
const uint32_t g_ps2RecompiledFunctionTableEnd = 0;
const uint32_t g_ps2RecompiledFunctionTableSlotCount = 0;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[1] = {};

class VU1Recompiler
{
public:
    using Decoded = VU1Interpreter::DecodedInstructionPair;

    VU1Recompiler(const uint8_t *code, uint32_t startPC, const std::vector<uint32_t> &roots,
                  uint32_t codeSize = PS2_VU1_CODE_SIZE)
        : m_code(code), m_start(startPC), m_roots(roots), m_codeSize(codeSize) {}

    // A region: every pair in [start, end) is an entry (a jump may land anywhere
    // in it), nothing outside it is compiled, and leaving it - or reaching a pair
    // that cannot be compiled - hands over at that pc.
    void setRegion(uint32_t start, uint32_t end, uint32_t delayEnd, const std::set<uint32_t> *extraEntries = nullptr,
                   const std::vector<uint32_t> &cuts = {})
    {
        m_regionStart = start;
        m_regionEnd = end;
        m_delayEnd = delayEnd;
        m_extraEntries = extraEntries;
        m_cuts = cuts;
    }
    std::vector<uint32_t> m_cuts;
    uint32_t segmentOf(uint32_t pc) const
    {
        uint32_t from = 0, to = 0;
        ps2Vu1RegionSegment(pc, m_regionStart, m_regionEnd, m_cuts.data(), static_cast<uint32_t>(m_cuts.size()), from, to);
        return from;
    }
    uint32_t m_delayEnd = 0;
    const std::set<uint32_t> *m_extraEntries = nullptr;
    // A region's entries that it actually compiled (after generate()).
    std::set<uint32_t> compiledEntries() const
    {
        std::set<uint32_t> out;
        for (uint32_t pc : regionEntries())
            if (m_normalSet.count(pc))
                out.insert(pc);
        return out;
    }

    // Returns false (with a reason) when the program can't be compiled.
    bool generate(uint64_t key, std::string &out, std::string &reason)
    {
        if (m_regionEnd > m_regionStart)
            regionPairs();
        else
            ps2Vu1ProgramPairs(m_code, m_codeSize, m_start, m_normal, m_delay, m_roots.data(),
                               static_cast<uint32_t>(m_roots.size()));
        m_normalSet.insert(m_normal.begin(), m_normal.end());
        std::set<uint32_t> delaySet(m_delay.begin(), m_delay.end());
        std::set<uint32_t> all = m_normalSet;
        all.insert(delaySet.begin(), delaySet.end());
        if (m_normal.empty())
            return fail(reason, m_start, "nothing compilable in the region");
        for (uint32_t pc : all)
        {
            const Decoded d = decode(pc);
            if (d.upperUsage.reserved || d.lowerUsage.reserved)
                return fail(reason, pc, "reserved instruction");
            if (d.dBit || d.tBit)
                return fail(reason, pc, "D/T halt bit");
            const bool branch = isBranch(d);
            if (d.eBit && branch)
                return fail(reason, pc, "E-bit on a branch");
        }
        for (uint32_t pc : delaySet)
        {
            const Decoded d = decode(pc);
            if (isBranch(d) || d.eBit)
                return fail(reason, pc, "branch / E-bit in a delay slot");
        }
        m_flagless = true;
        for (uint32_t pc : all)
        {
            const Decoded d = decode(pc);
            const uint32_t op = opHi(d);
            if (op == 0x11u || op == 0x15u)
                m_eagerFlags = true;
            // FSEQ/FSAND/FSOR, FMEQ/FMAND/FMOR read the status / MAC flags.
            if (op == 0x14u || op == 0x15u || op == 0x16u || op == 0x17u || op == 0x18u || op == 0x1Au || op == 0x1Bu)
                m_flagless = false;
        }
        static const bool s_keepFlags = std::getenv("VU1_RECOMP_KEEP_FLAGS") != nullptr;
        if (m_eagerFlags || s_keepFlags)
            m_flagless = false;
        m_needFlags.clear();
        m_skipsFlags = m_flagless;
        if (!m_flagless && !m_eagerFlags && !s_keepFlags)
            computeLiveFlagWriters(all, delaySet);

        std::ostringstream o;
        o << "static int vu1p_" << std::hex << key << std::dec << "(VU1Interpreter &vu, uint64_t budgetEnd)\n{\n"
          << "    using J = VU1Jit;\n    VU1State &S = J::st(vu);\n    uint32_t jumpTarget = 0;\n    uint64_t cyc = J::now(vu);\n"
          << "    // A run does not change the VU's data pointer or its size, so the address\n"
          << "    // arithmetic below uses these instead of re-reading them per access.\n"
          << "    uint8_t *const vuData = J::data(vu);\n"
          << "    const uint32_t vuDataSize = J::dataSize(vu);\n"
          << "    const uint32_t vuDataMask = vuDataSize - 1u;\n"
          << (m_skipsFlags ? "    J::noteFlagless(vu);\n" : "")
          << (m_regionEnd > m_regionStart ? regionPrologue() : std::string())
          << "/*PS2X_MARKVARS*/    switch (S.pc)\n    {\n";
        if (m_regionEnd > m_regionStart)
        {
            for (uint32_t pc : regionEntries())
                if (m_normalSet.count(pc))
                    o << "    case " << pc << "u: goto L_" << pc << ";\n";
        }
        else
            o << "    case " << m_start << "u: goto L_" << m_start << ";\n";
        o << "    default: return VU1CompiledContinue;\n    }\n";
        // Entry points: reached by jumps (state before them unknown). JR/JALR
        // can enter at the program start, the traced jump targets and call
        // return points; anywhere else leaves compiled code.
        std::set<uint32_t> jumpEntries = {m_start};
        jumpEntries.insert(m_roots.begin(), m_roots.end());
        if (m_regionEnd > m_regionStart)
            for (uint32_t pc : regionEntries())
                jumpEntries.insert(pc);
        std::set<uint32_t> entries = jumpEntries;
        clearPending();
        m_markVars.clear();
        m_hoist.clear();
        m_hoistVars.clear();
        for (uint32_t pc : m_normal)
        {
            const Decoded d = decode(pc);
            if (!isBranch(d))
                continue;
            const uint32_t op = opHi(d);
            if (op == 0x21u || op == 0x25u)
            {
                jumpEntries.insert(nextPc(nextPc(pc)));
                entries.insert(nextPc(nextPc(pc)));
            }
            if (op != 0x24u && op != 0x25u)
                entries.insert((pc + 8u + static_cast<uint32_t>(IMM11(d.lower) * 8)) & 0x3FFFu);
        }
        m_entries = entries;
        m_loopBack.clear();
        m_versionedBody.clear();
        if (versionLoops())
            findVersionedLoops(delaySet);
        // Forward dataflow over the program's labels: the timing / normalization
        // state at a label is the pessimistic merge of every static
        // predecessor's exit state (jump entries are unknown), iterated to a
        // fixed point.
        std::map<uint32_t, Rel> labelState;
        std::vector<uint32_t> work;
        for (uint32_t pc : jumpEntries)
            if (m_normalSet.count(pc))
            {
                labelState[pc] = Rel::unknown();
                work.push_back(pc);
            }
        std::vector<std::pair<uint32_t, History>> successors;
        while (!work.empty())
        {
            const uint32_t key = work.back();
            work.pop_back();
            History h = labelState[key].toHistory();
            std::ostringstream scratch;
            successors.clear();
            m_version = (key & kVersioned) != 0u;
            (void)emitInstance(scratch, key & ~kVersioned, h, &successors);
            m_version = false;
            for (auto &[next, exitHistory] : successors)
            {
                if (!isLabel(next))
                    continue;
                const Rel incoming = Rel::fromHistory(exitHistory);
                auto it = labelState.find(next);
                if (it == labelState.end())
                {
                    labelState[next] = incoming;
                    work.push_back(next);
                }
                else
                {
                    Rel merged = it->second;
                    merged.merge(incoming);
                    if (!(merged == it->second))
                    {
                        it->second = merged;
                        work.push_back(next);
                    }
                }
            }
        }

        bool dispatch = false;
        // Straight-line blocks, split at the entry points a jump can reach (and the
        // program start). Nothing else can enter a block part-way, so the block is a
        // place where state can live in locals - which is what the register caching
        // below will use. For now the only thing the split buys is one budget check
        // per block instead of one per instruction.
        const std::vector<uint32_t> normal(m_normal.begin(), m_normal.end());
        for (size_t index = 0; index < normal.size();)
        {
            size_t end = index + 1;
            while (end < normal.size() && !jumpEntries.count(normal[end]))
                ++end;
            for (size_t i = index; i < end; ++i)
            {
                const uint32_t pc = normal[i];
                const auto it = labelState.find(pc);
                History history = (it != labelState.end() ? it->second : Rel::unknown()).toHistory();
                m_suppressBudget = (i + 1 < end);
                m_blockNext = (i + 1 < end) ? normal[i + 1] : ~0u;
                if (i == index)
                    clearPending(); // block start (a jump entry); the previous block flushed
                o << "L_" << pc << ":\n    {\n";
                dispatch |= emitInstance(o, pc, history, nullptr);
                o << "    }\n";
                if (const auto loop = m_loopBack.find(pc); loop != m_loopBack.end())
                    emitSteadyCopy(o, loop->second, pc, labelState);
            }
            index = end;
        }
        m_suppressBudget = false;
        if (dispatch)
        {
            o << "L_dispatch:\n    switch (jumpTarget)\n    {\n";
            for (uint32_t label : jumpEntries)
                if (m_normalSet.count(label))
                {
                    if (m_regionEnd > m_regionStart)
                    {
                        const uint64_t mask = entryChunkMask(label);
                        char line[160];
                        std::snprintf(line, sizeof(line),
                                      "    case %uu: if ((intactChunks & 0x%016llxull) == 0x%016llxull) goto L_%u; break;\n",
                                      label, static_cast<unsigned long long>(mask),
                                      static_cast<unsigned long long>(mask), label);
                        o << line;
                    }
                    else
                        o << "    case " << label << "u: goto L_" << label << ";\n";
                }
            o << "    default: break;\n    }\n    return J::leaveAt(vu, cyc, jumpTarget);\n";
        }
        else
        {
            o << "    (void)jumpTarget;\n";
        }
        o << "}\n\n";
        out = o.str();
        {
            std::string decl;
            for (const auto &name : m_markVars)
                decl += "    uint64_t " + name + " = 0;\n";
            if (!decl.empty())
                decl = "    // Write cycles of deferred ready marks (see flushPending in vu1_recomp).\n" + decl;
            if (!m_hoistVars.empty())
                decl += "    // Loop-invariant VF reads, normalised at steady-copy entry (hoistInvariantReads).\n";
            for (const auto &var : m_hoistVars)
                decl += "    " + var + ";\n";
            for (size_t at = out.find("/*PS2X_HOIST_"); at != std::string::npos; at = out.find("/*PS2X_HOIST_", at))
            {
                const size_t end = out.find("*/", at) + 2;
                const uint32_t head = static_cast<uint32_t>(std::strtoul(out.c_str() + at + 13, nullptr, 10));
                const auto it = m_hoist.find(head);
                out.replace(at, end - at, it != m_hoist.end() ? it->second : std::string());
            }
            const size_t at = out.find("/*PS2X_MARKVARS*/");
            if (at != std::string::npos)
                out.replace(at, 17, decl);
        }
        if (localRegisters())
            localRegisterPass(out);
        return true;
    }

    // ------------------------------------------------ register file in locals
    // VU1_RECOMP_LOCAL_REGS=1 (experimental, off by default): VF, VI and ACC
    // live in function locals (V, VI, A) whose address never leaves the
    // function, so a store to VU memory (a char pointer) or a call into the
    // runtime cannot force the compiler to reload them. VU1State is refreshed
    // where code outside the program can see the registers: every exit
    // (through one label), around the interpreter fallbacks, and before
    // fmac4's exact recomputation (which reads its operands from VU1State).
    // Nothing else writes them while a compiled program runs: compiled
    // programs only run in the fast-commit model, which queues no VF/VI/ACC
    // writes.
    // Measured 2026-12-18 on the LCS captures (bit-exact): 4-5% slower than
    // the default. GCC keeps the 512-byte VF array on the stack in these
    // very large functions (no scalarization, extra copies); VI/ACC alone is
    // within noise. Reloads from VU1State are not what these programs pay
    // for; see docs/lcs-windows-perf-handoff.md.
    static bool localRegisters()
    {
        static const bool s_on = std::getenv("VU1_RECOMP_LOCAL_REGS") != nullptr;
        return s_on;
    }
    static void replaceAll(std::string &text, const std::string &from, const std::string &to)
    {
        std::string result;
        result.reserve(text.size());
        size_t pos = 0;
        for (;;)
        {
            const size_t at = text.find(from, pos);
            if (at == std::string::npos)
                break;
            result.append(text, pos, at - pos);
            result += to;
            pos = at + from.size();
        }
        result.append(text, pos, std::string::npos);
        text.swap(result);
    }
    // End of the statement starting at `from` (the `;` at bracket depth 0).
    static size_t statementEnd(const std::string &text, size_t from)
    {
        int depth = 0;
        for (size_t i = from; i < text.size(); ++i)
        {
            const char c = text[i];
            if (c == '(' || c == '[' || c == '{')
                ++depth;
            else if (c == ')' || c == ']' || c == '}')
                --depth;
            else if (c == ';' && depth == 0)
                return i;
        }
        return std::string::npos;
    }
    void localRegisterPass(std::string &out) const
    {
        static const char *kSpill =
            "std::memcpy(S.vf, V, sizeof(V)); std::memcpy(S.vi, VI, sizeof(VI)); std::memcpy(S.acc, A, sizeof(A));";
        static const char *kReload =
            "std::memcpy(V, S.vf, sizeof(V)); std::memcpy(VI, S.vi, sizeof(VI)); std::memcpy(A, S.acc, sizeof(A));";
        // Register accesses.
        replaceAll(out, "S.vf[", "V[");
        replaceAll(out, "S.vi[", "VI[");
        replaceAll(out, "S.acc", "A");
        // Branch reads of VI.
        {
            std::string result;
            size_t pos = 0;
            const std::string key = "J::branchVi<";
            for (;;)
            {
                const size_t at = out.find(key, pos);
                if (at == std::string::npos)
                    break;
                const size_t close = out.find(">(vu)", at);
                const std::string reg = out.substr(at + key.size(), close - at - key.size());
                result.append(out, pos, at - pos);
                result += "J::branchViL<" + reg + ">(vu, VI[" + reg + "])";
                pos = close + 5;
            }
            result.append(out, pos, std::string::npos);
            out.swap(result);
        }
        // Interpreter fallbacks read and write VU1State.
        for (const char *call : {"J::execLower(", "J::execUpper("})
        {
            std::string result;
            size_t pos = 0;
            for (;;)
            {
                const size_t at = out.find(call, pos);
                if (at == std::string::npos)
                    break;
                const size_t end = statementEnd(out, at);
                result.append(out, pos, at - pos);
                result += std::string("{ ") + kSpill + " " + out.substr(at, end + 1 - at) + " " + kReload + " }";
                pos = end + 1;
            }
            result.append(out, pos, std::string::npos);
            out.swap(result);
        }
        // fmac4's rare exact-recomputation path reads its operands from
        // VU1State (VU1Interpreter::calculateFmacExactResult): give it a
        // callable that stores VF and ACC first. It only runs on that path.
        {
            std::string result;
            size_t pos = 0;
            const std::string key = "J::fmac4<";
            for (;;)
            {
                const size_t at = out.find(key, pos);
                if (at == std::string::npos)
                    break;
                const size_t end = statementEnd(out, at);
                const size_t close = out.rfind(')', end);
                result.append(out, pos, close - pos);
                result += ", [&]() { std::memcpy(S.vf, V, sizeof(V)); std::memcpy(S.acc, A, sizeof(A)); }";
                pos = close;
            }
            result.append(out, pos, std::string::npos);
            out.swap(result);
        }
        // Every exit goes through L_spill, which stores the registers back.
        {
            std::string result;
            size_t pos = 0;
            const std::string key = "return J::";
            for (;;)
            {
                const size_t at = out.find(key, pos);
                if (at == std::string::npos)
                    break;
                const size_t end = statementEnd(out, at);
                result.append(out, pos, at - pos);
                result += "{ exitCode = " + out.substr(at + 7, end - at - 7) + "; goto L_spill; }";
                pos = end + 1;
            }
            result.append(out, pos, std::string::npos);
            out.swap(result);
        }
        // Prologue: the locals, loaded once per call.
        const std::string anchor = "    VU1State &S = J::st(vu);\n";
        const size_t at = out.find(anchor);
        if (at != std::string::npos)
            out.insert(at + anchor.size(),
                       std::string("    // Register file in locals (see localRegisterPass in vu1_recomp).\n"
                                   "    alignas(16) float V[32][4];\n    alignas(16) float A[4];\n    int32_t VI[16];\n"
                                   "    int exitCode = VU1CompiledContinue;\n    ") +
                           kReload + "\n");
        // Epilogue before the function's closing brace.
        const size_t close = out.rfind("}\n");
        if (close != std::string::npos)
            out.insert(close, std::string("L_spill:\n    ") + kSpill + "\n    return exitCode;\n");
    }

private:
    // Suppressed while emitting a straight-line block: the budget is checked once,
    // on the block's last instruction, instead of before every one. The check only
    // decides when the host regains control, not what the program computes, so the
    // slice boundary moves by at most a block's worth of cycles.
    bool m_suppressBudget = false;
    uint32_t m_codeSize = PS2_VU1_CODE_SIZE;

    enum class Context
    {
        Normal,
        BranchDelay, // locals `taken`, `target` describe the pending branch
        EbitDelay,
    };

    // Static lower bound on operand readiness along straight-line code. Each
    // pair takes at least one cycle, so a VF/VI write by pair j with latency
    // L can't stall pair k >= j + L. `ready` holds j + L per register lane;
    // after a jump entry, unknown earlier writers (latency <= 4) are bounded
    // by entry + 3. ACC forwards in one cycle and never stalls.
    struct History
    {
        uint32_t index = 0;
        uint32_t vf[32][4] = {};
        uint32_t vi[16] = {};
        // Lanes known to hold PS2-normalized values (FMAC results etc.), whose
        // operand normalization can be skipped.
        bool norm[32][4] = {};
        bool accNorm[4] = {};
        void reset()
        {
            for (auto &reg : norm)
                for (bool &lane : reg)
                    lane = false;
            for (bool &lane : accNorm)
                lane = false;
            for (bool &lane : norm[0])
                lane = true; // VF0 = (0, 0, 0, 1)
            for (auto &reg : vf)
                for (uint32_t &lane : reg)
                    lane = index + 3u;
            for (uint32_t &reg : vi)
                reg = index + 3u;
        }
    };

    // History relative to a label (what the dataflow merges): pairs until a
    // lane may still be in flight (<= 3), and known-normalized lanes.
    struct Rel
    {
        uint8_t vf[32][4] = {};
        uint8_t vi[16] = {};
        bool norm[32][4] = {};
        bool accNorm[4] = {};

        static Rel unknown()
        {
            Rel r;
            for (auto &reg : r.vf)
                for (uint8_t &lane : reg)
                    lane = 3;
            for (uint8_t &reg : r.vi)
                reg = 3;
            for (bool &lane : r.norm[0])
                lane = true;
            return r;
        }
        static Rel fromHistory(const History &h)
        {
            Rel r;
            for (uint32_t reg = 0; reg < 32u; ++reg)
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    r.vf[reg][c] = static_cast<uint8_t>(h.vf[reg][c] > h.index ? std::min<uint32_t>(h.vf[reg][c] - h.index, 3u) : 0u);
                    r.norm[reg][c] = h.norm[reg][c];
                }
            for (uint32_t reg = 0; reg < 16u; ++reg)
                r.vi[reg] = static_cast<uint8_t>(h.vi[reg] > h.index ? std::min<uint32_t>(h.vi[reg] - h.index, 3u) : 0u);
            for (uint32_t c = 0; c < 4u; ++c)
                r.accNorm[c] = h.accNorm[c];
            return r;
        }
        History toHistory() const
        {
            History h;
            h.index = 0;
            for (uint32_t reg = 0; reg < 32u; ++reg)
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    h.vf[reg][c] = vf[reg][c];
                    h.norm[reg][c] = norm[reg][c];
                }
            for (uint32_t reg = 0; reg < 16u; ++reg)
                h.vi[reg] = vi[reg];
            for (uint32_t c = 0; c < 4u; ++c)
                h.accNorm[c] = accNorm[c];
            return h;
        }
        void merge(const Rel &other)
        {
            for (uint32_t reg = 0; reg < 32u; ++reg)
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    vf[reg][c] = std::max(vf[reg][c], other.vf[reg][c]);
                    norm[reg][c] = norm[reg][c] && other.norm[reg][c];
                }
            for (uint32_t reg = 0; reg < 16u; ++reg)
                vi[reg] = std::max(vi[reg], other.vi[reg]);
            for (uint32_t c = 0; c < 4u; ++c)
                accNorm[c] = accNorm[c] && other.accNorm[c];
        }
        bool operator==(const Rel &other) const { return std::memcmp(this, &other, sizeof(Rel)) == 0; }
    };

    const uint8_t *m_code;
    uint32_t m_start;
    std::vector<uint32_t> m_roots;
    std::vector<uint32_t> m_normal, m_delay;
    std::set<uint32_t> m_normalSet;
    bool m_eagerFlags = false; // FSSET/FCSET present

    // ------------------------------------------------ deferred ready marks
    // A pair's VF/VI ready time is only read by later stall checks (which the
    // History makes static) and by the interpreter once compiled code exits.
    // Instead of storing it per pair, the write cycle goes into a local and the
    // ready time is stored only at exits and non-fallthrough edges, and only
    // while it can still be in the future. ACC marks (latency 1) are always
    // past by the next pair, so they are not stored at all.
    struct Pending
    {
        bool live = false;
        std::string var;     // local holding the writing pair's cycle
        uint32_t latency = 0;
        uint32_t at = 0;     // m_pairCounter of the write
    };
    Pending m_pendVf[32][4];
    Pending m_pendVi[16];
    uint32_t m_preDoneVf[32][4] = {}; // counter by which a pre-deferral memory value is ready
    uint32_t m_preDoneVi[16] = {};
    uint32_t m_pairCounter = 0;
    std::set<std::string> m_markVars;
    std::set<uint32_t> m_entries;
    uint32_t m_blockNext = ~0u;      // pc of the pair emitted right after this one (same block)
    bool m_analysis = false;
    static bool deferMarks()
    {
        static const bool s_eager = std::getenv("VU1_RECOMP_EAGER_MARKS") != nullptr;
        return !s_eager;
    }
    void clearPending()
    {
        for (auto &reg : m_pendVf)
            for (auto &p : reg)
                p.live = false;
        for (auto &p : m_pendVi)
            p.live = false;
    }
    bool anyPending() const
    {
        for (const auto &reg : m_pendVf)
            for (const auto &p : reg)
                if (p.live)
                    return true;
        for (const auto &p : m_pendVi)
            if (p.live)
                return true;
        return false;
    }
    // Stores of every pending mark (state after them = eager marking).
    std::string flushText() const
    {
        std::string text;
        for (uint32_t reg = 0; reg < 32u; ++reg)
        {
            bool done[4] = {};
            for (uint32_t c = 0; c < 4u; ++c)
            {
                const Pending &p = m_pendVf[reg][c];
                if (!p.live || done[c])
                    continue;
                uint32_t lanes = 0;
                for (uint32_t d = c; d < 4u; ++d)
                {
                    const Pending &q = m_pendVf[reg][d];
                    if (q.live && !done[d] && q.var == p.var && q.latency == p.latency)
                    {
                        lanes |= VU1Jit::lane(d);
                        done[d] = true;
                    }
                }
                text += " J::markVfAt<" + std::to_string(reg) + ", " + std::to_string(lanes) + ">(vu, " + p.var + " + " +
                        std::to_string(p.latency) + "u);";
            }
        }
        for (uint32_t reg = 0; reg < 16u; ++reg)
            if (m_pendVi[reg].live)
                text += " J::markViAt<" + std::to_string(reg) + ">(vu, " + m_pendVi[reg].var + " + " +
                        std::to_string(m_pendVi[reg].latency) + "u);";
        return text;
    }
    // Emits the stores and forgets the pending marks (control leaves the run).
    void flushPending(std::ostringstream &o)
    {
        const std::string text = flushText();
        if (!text.empty())
            o << "   " << text << "\n";
        clearPending();
    }
    // Start of a pair: drop marks that can no longer be in the future, and rebase
    // lanes with nothing pending on the History's bound for what memory holds.
    void beginPairMarks(const History &h)
    {
        for (uint32_t reg = 0; reg < 32u; ++reg)
            for (uint32_t c = 0; c < 4u; ++c)
            {
                Pending &p = m_pendVf[reg][c];
                if (p.live && m_pairCounter - p.at >= p.latency && m_pairCounter >= m_preDoneVf[reg][c])
                    p.live = false;
                if (!p.live)
                    m_preDoneVf[reg][c] = m_pairCounter + (h.vf[reg][c] > h.index ? h.vf[reg][c] - h.index : 0u);
            }
        for (uint32_t reg = 0; reg < 16u; ++reg)
        {
            Pending &p = m_pendVi[reg];
            if (p.live && m_pairCounter - p.at >= p.latency && m_pairCounter >= m_preDoneVi[reg])
                p.live = false;
            if (!p.live)
                m_preDoneVi[reg] = m_pairCounter + (h.vi[reg] > h.index ? h.vi[reg] - h.index : 0u);
        }
    }
    std::string markVar(uint32_t pc, char unit)
    {
        std::string name = "mk" + std::to_string(pc) + unit;
        if (!m_analysis)
            m_markVars.insert(name);
        return name;
    }

public:
    // No MAC/status flag reader: FMACs queue no flags (MAC/status are then
    // not maintained, which no VU1 program in the capture set can observe).
    bool m_flagless = false;

private:
    // Flag liveness (programs with readers): only FMACs whose MAC/status
    // entry a reader can observe queue flags. A reader sees the latest entry
    // committed 4 cycles after its FMAC; every pair takes >= 1 cycle, so the
    // candidates are all writers 1-3 pairs back plus the first writer >= 4
    // pairs back on every path. Program exits (E-bit, JR/JALR) count as
    // readers (the next program or a return point may read right away).
    std::set<uint32_t> m_needFlags; // pairs whose FMAC must queue flags
    bool m_skipsFlags = false;      // some FMAC skips its flags
    bool m_pairFlags = true;        // current pair's FMAC queues flags

    static bool upperWritesFlags(uint32_t upper)
    {
        if ((upper & 0x01E00000u) == 0u) // DEST = 0: no flag entry
            return false;
        const uint32_t funct = upper & 0x3Fu;
        if (funct < 0x3Cu)
            return !((funct >= 0x10u && funct <= 0x17u) || funct == 0x1Du || funct == 0x1Fu || funct == 0x2Bu ||
                     funct == 0x2Fu || funct >= 0x30u);
        const uint32_t op = (funct & 3u) | (((upper >> 6) & 0x1Fu) << 2);
        return !((op >= 0x10u && op <= 0x17u) || op == 0x1Du || op == 0x1Fu || op >= 0x2Fu || op == 0x2Bu);
    }

    void computeLiveFlagWriters(const std::set<uint32_t> &all, const std::set<uint32_t> &delaySet)
    {
        std::map<uint32_t, std::vector<uint32_t>> preds;
        std::vector<uint32_t> exits; // last pairs before leaving the program
        for (uint32_t pc : all)
        {
            const Decoded d = decode(pc);
            const uint32_t next = nextPc(pc);
            if (!delaySet.count(pc) || m_normalSet.count(pc))
            {
                // A pair that starts a delay slot sequence.
                if (isBranch(d) || d.eBit)
                {
                    preds[next].push_back(pc);
                    if (d.eBit)
                        exits.push_back(next);
                    else
                    {
                        const uint32_t op = opHi(d);
                        if (op == 0x24u || op == 0x25u) // JR/JALR: dynamic target
                            exits.push_back(next);
                        else
                        {
                            const uint32_t target = (pc + 8u + static_cast<uint32_t>(IMM11(d.lower) * 8)) & 0x3FFFu;
                            preds[target].push_back(next);
                            if (op != 0x20u && op != 0x21u) // conditional: also falls through
                                preds[nextPc(next)].push_back(next);
                        }
                    }
                }
                else
                {
                    preds[next].push_back(pc);
                }
            }
        }
        std::set<std::pair<uint32_t, uint32_t>> visited;
        std::vector<std::pair<uint32_t, uint32_t>> work; // (pair, distance before the reader)
        auto pushPreds = [&](uint32_t pc, uint32_t distance)
        {
            const auto it = preds.find(pc);
            if (it == preds.end())
                return;
            for (uint32_t p : it->second)
                work.emplace_back(p, std::min(distance, 4u));
        };
        for (uint32_t pc : all)
        {
            const uint32_t op = opHi(decode(pc));
            if (op == 0x14u || op == 0x15u || op == 0x16u || op == 0x17u || op == 0x18u || op == 0x1Au || op == 0x1Bu)
                pushPreds(pc, 1u);
        }
        for (uint32_t pc : exits)
            work.emplace_back(pc, 1u);
        while (!work.empty())
        {
            const auto [pc, distance] = work.back();
            work.pop_back();
            if (!visited.insert({pc, distance}).second)
                continue;
            if (upperWritesFlags(decode(pc).upper))
            {
                m_needFlags.insert(pc);
                if (distance >= 4u)
                    continue; // the entry this path's reader sees
            }
            pushPreds(pc, distance + 1u);
        }
        for (uint32_t pc : all)
            if (upperWritesFlags(decode(pc).upper) && !m_needFlags.count(pc))
                m_skipsFlags = true;
        static const bool s_verbose = std::getenv("VU1_RECOMP_VERBOSE") != nullptr;
        if (s_verbose)
            std::fprintf(stderr, "flag liveness: %zu of the FMACs queue flags\n", m_needFlags.size());
    }
    // Normalization tracking for the pair being emitted.
    const History *m_hist = nullptr;
    struct NormWrite
    {
        uint32_t reg = 0;   // 32 = ACC
        uint32_t lanes = 0;
        int kind = 0;       // 0 none, 1 normalized, 2 unknown, 3 copy, 4 rotate-copy
        uint32_t source = 0;
    };
    NormWrite m_upperNorm, m_lowerNorm;
    VU1Interpreter m_decoder{VU1Interpreter::Unit::VU1};

    // A static transfer: to the label when it is compiled here, otherwise out to
    // whatever runs that pc (a region's edge, or a pair it could not compile).
    std::string go(uint32_t from, uint32_t pc) const
    {
        const std::string leave = "return J::leaveAt(vu, cyc, " + std::to_string(pc) + "u);";
        if (!m_normalSet.count(pc))
            return leave;
        // In a region, into another segment (another upload can be there): only
        // while the chunks the code from there reaches are as compiled.
        if (m_regionEnd > m_regionStart && segmentOf(from) != segmentOf(pc))
        {
            const uint64_t mask = entryChunkMask(pc);
            char text[320];
            std::snprintf(text, sizeof(text),
                          "{ intactChunks = J::regionChunks(vu, s_regionGeneration, s_regionChunks, %uu, %uu, k_chunkHash); "
                          "if ((intactChunks & 0x%016llxull) == 0x%016llxull) goto L_%u; %s }",
                          m_regionStart, m_delayEnd, static_cast<unsigned long long>(mask),
                          static_cast<unsigned long long>(mask), pc, leave.c_str());
            return text;
        }
        return "goto L_" + std::to_string(pc) + ";";
    }

    // Where a jump into the region can land: its first pair, and the pair after
    // every program end (E-bit), unconditional jump (B, JR) or call (BAL, JALR) -
    // where routines start, and what a jump table points at. Every JR target the
    // LCS recordings took is one of these.
    std::set<uint32_t> regionEntries() const
    {
        std::set<uint32_t> entries = {m_regionStart};
        for (uint32_t pc = m_regionStart; pc + 8u <= m_regionEnd; pc += 8u)
        {
            const Decoded d = decode(pc);
            const uint32_t op = opHi(d);
            if (d.eBit || op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u)
                if (pc + 16u < m_regionEnd)
                    entries.insert(pc + 16u);
        }
        // Static branch targets inside the region are not entries: ordinary flow
        // reaches them, with known pipeline state (each entry costs that). The
        // same kinds of place in every other upload of this unit are: a return or
        // a jump from code loaded elsewhere lands in this one.
        if (m_extraEntries)
            for (auto it = m_extraEntries->lower_bound(m_regionStart); it != m_extraEntries->end() && *it < m_regionEnd; ++it)
                entries.insert(*it);
        return entries;
    }

    // The region's pairs: what its entries reach inside it. A branch whose delay
    // slot is not compilable, or outside the region, is left out (a jump to it
    // leaves compiled code), and so is anything else that would make the program
    // fail. Branch targets outside stay outside.
    void regionPairs()
    {
        std::set<uint32_t> bad;
        const std::set<uint32_t> entries = regionEntries();
        for (int pass = 0; pass < 4; ++pass)
        {
            std::vector<uint32_t> roots;
            for (uint32_t pc : entries)
                if (!bad.count(pc))
                    roots.push_back(pc);
            std::vector<uint32_t> normal, delay;
            ps2Vu1ProgramPairs(m_code, m_codeSize, m_regionStart, normal, delay, roots.data(),
                               static_cast<uint32_t>(roots.size()));
            m_normal.clear();
            m_delay.clear();
            for (uint32_t pc : normal)
                if (pc >= m_regionStart && pc + 8u <= m_regionEnd && !bad.count(pc))
                    m_normal.push_back(pc);
            for (uint32_t pc : delay)
                if (pc >= m_regionStart && pc + 8u <= m_delayEnd)
                    m_delay.push_back(pc);
            const size_t before = bad.size();
            for (uint32_t pc : m_normal)
            {
                const Decoded d = decode(pc);
                const bool branch = isBranch(d);
                bool ok = !(d.upperUsage.reserved || d.lowerUsage.reserved || d.dBit || d.tBit || (d.eBit && branch));
                if (ok && (branch || d.eBit))
                {
                    const uint32_t slot = nextPc(pc);
                    const Decoded ds = decode(slot);
                    ok = slot >= m_regionStart && slot + 8u <= m_delayEnd && !isBranch(ds) && !ds.eBit &&
                         !(ds.upperUsage.reserved || ds.lowerUsage.reserved || ds.dBit || ds.tBit);
                }
                if (!ok)
                    bad.insert(pc);
            }
            if (bad.size() == before)
                break;
        }
        std::vector<uint32_t> kept;
        for (uint32_t pc : m_normal)
            if (!bad.count(pc))
                kept.push_back(pc);
        m_normal.swap(kept);
        // Delay slots of the branches kept, only.
        std::set<uint32_t> slots;
        for (uint32_t pc : m_normal)
        {
            const Decoded d = decode(pc);
            if (isBranch(d) || d.eBit)
                slots.insert(nextPc(pc));
        }
        m_delay.assign(slots.begin(), slots.end());
    }

    // ------------------------------------------------ loop versioning
    // A loop closed by a conditional backward branch over a straight-line body
    // gets a second copy of its body (labels Lv_<pc>) for the iterations after
    // the first. Both copies' back edges go to that copy, so its head state is
    // the merge of the back edges alone; the original head also merges whatever
    // reaches the loop from outside - often a jump entry, i.e. every register
    // possibly in flight and nothing known to be normalized. The steady copy then
    // keeps only the stall checks and normalizations the loop itself needs.
    // Jumps and branches from outside into the body land in the original copy
    // only, so they do not stop a loop from being copied; nor does the body
    // crossing a region segment (the copy keeps the check, see goSteady).
    // Off with VU1_RECOMP_NO_LOOP_COPY=1.
    static constexpr uint32_t kVersioned = 0x10000u; // label key of a pc in a steady copy
    std::map<uint32_t, uint32_t> m_loopBack;         // closing branch pc -> loop head
    std::set<uint32_t> m_versionedBody;              // pairs that have a steady copy
    bool m_version = false;                          // analysing / emitting a steady copy

    static bool versionLoops()
    {
        static const bool s_on = std::getenv("VU1_RECOMP_NO_LOOP_COPY") == nullptr;
        return s_on;
    }
    bool isLabel(uint32_t key) const
    {
        return (key & kVersioned) ? m_versionedBody.count(key & ~kVersioned) != 0u : m_normalSet.count(key) != 0u;
    }
    void findVersionedLoops(const std::set<uint32_t> &delaySet)
    {
        for (uint32_t back : m_normal)
        {
            const Decoded d = decode(back);
            const uint32_t op = opHi(d);
            if (!isBranch(d) || op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u)
                continue; // conditional branches only
            const uint32_t head = (back + 8u + static_cast<uint32_t>(IMM11(d.lower) * 8)) & 0x3FFFu;
            if (head > back || (back - head) / 8u >= 64u || !delaySet.count(nextPc(back)))
                continue;
            if (!staysCompiled(back, head))
                continue;
            bool ok = !m_versionedBody.count(back);
            for (uint32_t pc = head; ok && pc < back; pc += 8u)
            {
                const Decoded b = decode(pc);
                ok = m_normalSet.count(pc) && !m_versionedBody.count(pc) && !isBranch(b) && !b.eBit &&
                     staysCompiled(pc, pc + 8u);
            }
            if (!ok)
                continue;
            m_loopBack[back] = head;
            for (uint32_t pc = head; pc <= back; pc += 8u)
                m_versionedBody.insert(pc);
        }
        static const bool s_verbose = std::getenv("VU1_RECOMP_VERBOSE") != nullptr;
        if (s_verbose && !m_loopBack.empty())
            std::fprintf(stderr, "loop copies: %zu (%zu pairs)\n", m_loopBack.size(), m_versionedBody.size());
    }
    // Whether go(from, pc) can stay in this program's code (it may check the
    // region's chunks first).
    bool staysCompiled(uint32_t from, uint32_t pc) const
    {
        return go(from, pc).find("goto L_" + std::to_string(pc) + ";") != std::string::npos;
    }
    // go() into a steady copy: the same transfer and the same region check, to
    // the copy's label. The check stays: a jump may have entered the loop past
    // the place where the original copy checks.
    std::string goSteady(uint32_t from, uint32_t pc) const
    {
        std::string text = go(from, pc);
        const std::string label = "goto L_" + std::to_string(pc) + ";";
        const size_t at = text.find(label);
        if (at != std::string::npos)
            text.replace(at, label.size(), "goto Lv_" + std::to_string(pc) + ";");
        return text;
    }
    // The steady copy of the loop [head, back], emitted after the original's
    // closing branch. One budget check per iteration, at its head (the original
    // relies on its stall checks, which this copy may no longer have).
    void emitSteadyCopy(std::ostringstream &out, uint32_t head, uint32_t back, const std::map<uint32_t, Rel> &labelState)
    {
        const bool savedSuppress = m_suppressBudget;
        const uint32_t savedNext = m_blockNext;
        std::ostringstream o; // the copy, before hoistInvariantReads
        m_version = true;
        for (uint32_t pc = head; pc <= back; pc += 8u)
        {
            const auto it = labelState.find(pc | kVersioned);
            History history = (it != labelState.end() ? it->second : Rel::unknown()).toHistory();
            m_suppressBudget = pc != head;
            m_blockNext = pc < back ? pc + 8u : ~0u;
            if (pc == head)
                clearPending(); // entered by back edges only, which flush
            o << "Lv_" << pc << ":\n    {\n";
            (void)emitInstance(o, pc, history, nullptr);
            o << "    }\n";
        }
        m_version = false;
        m_suppressBudget = savedSuppress;
        m_blockNext = savedNext;
        std::string text = o.str();
        m_hoist[head] = hoistInvariantReads(text, head, back);
        out << text;
    }
    // A VF register the steady copy reads but never writes holds the same value
    // through every iteration, so its normalisation (N4, or N of a broadcast
    // lane) is done once, where the original copy's back edge enters the steady
    // copy, into a function local.
    // Nothing else writes VF while the copy runs: no interpreter fallback in it
    // (execLower/execUpper) and, checked at entry, no interpreter-queued VF write
    // pending (commit would apply it mid-loop) - otherwise it leaves at the head.
    // Off with VU1_RECOMP_NO_LOOP_HOIST=1.
    std::map<uint32_t, std::string> m_hoist;    // steady copy head -> entry code
    std::vector<std::string> m_hoistVars;       // declarations of the hoisted reads' locals
    static bool hoistLoops()
    {
        static const bool s_on = std::getenv("VU1_RECOMP_NO_LOOP_HOIST") == nullptr;
        return s_on;
    }
    std::string hoistInvariantReads(std::string &text, uint32_t head, uint32_t back)
    {
        if (!hoistLoops() || text.find("execLower") != std::string::npos ||
            text.find("execUpper") != std::string::npos)
            return {};
        bool written[32] = {};
        written[0] = true; // constant, normal already
        for (uint32_t pc = head; pc <= back + 8u; pc += 8u)
        {
            const Decoded d = decode(pc);
            written[d.upperUsage.vfWrite.reg & 31u] = true;
            written[d.lowerUsage.vfWrite.reg & 31u] = true;
        }
        // Any other reference that is not a read (load4, or a lane read) counts too.
        for (size_t at = text.find("S.vf["); at != std::string::npos; at = text.find("S.vf[", at + 5))
        {
            const uint32_t reg = static_cast<uint32_t>(std::strtoul(text.c_str() + at + 5, nullptr, 10)) & 31u;
            const bool load = at >= 9 && text.compare(at - 9, 9, "J::load4(") == 0;
            size_t end = text.find(']', at) + 1;
            bool read = load;
            if (!load && end < text.size() && text[end] == '[')
            {
                end = text.find(']', end) + 1;
                while (end < text.size() && text[end] == ' ')
                    ++end;
                read = !(end < text.size() && text[end] == '=' && (end + 1 >= text.size() || text[end + 1] != '='));
            }
            if (!read)
                written[reg] = true;
        }
        std::string entry;
        for (uint32_t reg = 1; reg < 32u; ++reg)
        {
            if (written[reg])
                continue;
            const std::string use = "J::N4(J::load4(S.vf[" + std::to_string(reg) + "]))";
            if (text.find(use) == std::string::npos)
                continue;
            const std::string var = "hv" + std::to_string(head) + "_" + std::to_string(reg);
            for (size_t at = text.find(use); at != std::string::npos; at = text.find(use, at + var.size()))
                text.replace(at, use.size(), var);
            m_hoistVars.push_back("__m128 " + var + " = _mm_setzero_ps()");
            entry += var + " = " + use + "; ";
        }
        // Broadcast operands of the same registers: one normalised lane each.
        for (uint32_t reg = 1; reg < 32u; ++reg)
            for (uint32_t c = 0; c < 4u && !written[reg]; ++c)
            {
                const std::string use = "J::N(S.vf[" + std::to_string(reg) + "][" + std::to_string(c) + "])";
                if (text.find(use) == std::string::npos)
                    continue;
                const std::string var = "hs" + std::to_string(head) + "_" + std::to_string(reg) + "_" + std::to_string(c);
                for (size_t at = text.find(use); at != std::string::npos; at = text.find(use, at + var.size()))
                    text.replace(at, use.size(), var);
                m_hoistVars.push_back("float " + var + " = 0.0f");
                entry += var + " = " + use + "; ";
            }
        if (entry.empty())
            return {};
        return "if (!J::vfQueueIdle(vu)) return J::leaveAt(vu, cyc, " + std::to_string(head) + "u); " + entry;
    }

    uint32_t m_regionStart = 0, m_regionEnd = 0;

    // A region's 256-byte chunk hashes (what regionChunks compares) and state.
    std::string regionPrologue() const
    {
        std::string text = "    static thread_local uint64_t s_regionGeneration = ~0ull; // VU1 runs on several threads\n    static thread_local uint64_t s_regionChunks = 0;\n"
                           "    uint64_t intactChunks = 0;\n    static const uint64_t k_chunkHash[] = {";
        for (uint32_t from = m_regionStart; from < m_delayEnd; from += 256u)
        {
            char hex[32];
            std::snprintf(hex, sizeof(hex), "0x%016llxull, ",
                          static_cast<unsigned long long>(VU1Jit::codeHash(m_code, from, std::min(m_delayEnd, from + 256u))));
            text += hex;
        }
        return text + "0ull};\n    (void)intactChunks;\n";
    }
    // The chunks the code reached from `entry` lies in (see ps2Vu1RegionEntryPairs).
    uint64_t entryChunkMask(uint32_t entry) const
    {
        std::vector<uint32_t> pairs;
        ps2Vu1RegionEntryPairs(m_code, m_codeSize, entry, m_regionStart, m_regionEnd, m_delayEnd, pairs, m_cuts.data(),
                               static_cast<uint32_t>(m_cuts.size()));
        uint64_t mask = 0u;
        for (uint32_t pc : pairs)
        {
            mask |= 1ull << std::min(63u, (pc - m_regionStart) / 256u);
            mask |= 1ull << std::min(63u, (pc + 7u - m_regionStart) / 256u);
        }
        return mask;
    }

    static bool fail(std::string &reason, uint32_t pc, const char *what)
    {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%s at 0x%x", what, pc);
        reason = buf;
        return false;
    }

    Decoded decode(uint32_t pc) const { return m_decoder.decodeInstructionPair(m_code, pc); }

    static uint32_t opHi(const Decoded &d) { return d.iBit ? 0xFFu : (d.lower >> 25) & 0x7Fu; }
    static bool isBranch(const Decoded &d)
    {
        const uint32_t op = opHi(d);
        return op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u || op == 0x28u || op == 0x29u ||
               (op >= 0x2Cu && op <= 0x2Fu);
    }
    uint32_t nextPc(uint32_t pc) const { return pc + 8u >= m_codeSize ? 0u : pc + 8u; }

    // --------------------------------------------------------------- pairs

    // Returns true when it jumps through the shared JR dispatch.
    // `successors` (analysis): static successor labels with the exit state.
    bool emitInstance(std::ostringstream &o, uint32_t pc, History &h, std::vector<std::pair<uint32_t, History>> *successors)
    {
        const Decoded d = decode(pc);
        const bool branch = isBranch(d);
        m_analysis = successors != nullptr;
        // (No entry reaches a steady copy: its head is cleared by emitSteadyCopy.)
        if (m_analysis || (!m_version && m_entries.count(pc)))
            clearPending(); // analysis, or an entry: nothing deferred reaches here
        if (branch)
            o << "    bool taken = false;\n    uint32_t target = 0;\n";
        emitPair(o, pc, d, Context::Normal, h);
        const uint32_t next = nextPc(pc);
        if (branch)
        {
            // Delay slot, then the branch.
            const Decoded ds = decode(next);
            emitPair(o, next, ds, Context::BranchDelay, h);
            flushPending(o);
            const uint32_t op = opHi(d);
            if (op == 0x24u || op == 0x25u)
            {
                // In a region every jump through a register hands over, so the
                // code at the target is checked against its own key first.
                if (m_regionEnd > m_regionStart)
                {
                    // Unless the chunks the target's code reaches are all still loaded
                    // (checked once per upload, see L_dispatch): then it is one of the
                    // region's own entries, as compiled.
                    char check[200];
                    std::snprintf(check, sizeof(check),
                                  "    jumpTarget = target;\n    intactChunks = J::regionChunks(vu, s_regionGeneration, "
                                  "s_regionChunks, %uu, %uu, k_chunkHash);\n    goto L_dispatch;\n",
                                  m_regionStart, m_delayEnd);
                    o << check;
                    return true;
                }
                o << "    jumpTarget = target;\n    goto L_dispatch;\n";
                return true;
            }
            else
            {
                const int32_t imm = IMM11(d.lower);
                const uint32_t dest = (pc + 8u + static_cast<uint32_t>(imm * 8)) & 0x3FFFu;
                // A versioned loop's back edge (from either copy) goes to the steady copy.
                const bool backEdge = m_loopBack.count(pc) != 0u;
                if (successors)
                {
                    successors->emplace_back(backEdge ? (dest | kVersioned) : dest, h);
                    if (op != 0x20u && op != 0x21u)
                        successors->emplace_back(nextPc(next), h);
                }
                std::string toDest = backEdge ? goSteady(pc, dest) : go(pc, dest);
                // Entering a steady copy from the original: the copy's hoisted reads
                // (emitSteadyCopy) are taken here.
                if (backEdge && !m_version)
                    toDest = "{ /*PS2X_HOIST_" + std::to_string(dest) + "*/ " + toDest + " }";
                if (op == 0x20u || op == 0x21u)
                    o << "    " << toDest << "\n";
                else
                    o << "    if (taken) " << toDest << "\n    " << go(pc, nextPc(next)) << "\n";
            }
        }
        else if (d.eBit)
        {
            const Decoded ds = decode(next);
            emitPair(o, next, ds, Context::EbitDelay, h);
            flushPending(o);
            o << "    return J::ended(vu, cyc);\n";
        }
        else
        {
            // In a loop's steady copy the body falls through to its own copy of the next pair.
            if (successors)
                successors->emplace_back(m_version ? (next | kVersioned) : next, h);
            const std::string plain = (m_version ? "goto Lv_" : "goto L_") + std::to_string(next) + ";";
            const std::string edge = m_version ? goSteady(pc, next) : go(pc, next);
            // Stay deferred only into the next pair of this block, entered from here alone.
            if (!(next == m_blockNext && (m_version || !m_entries.count(next)) && edge == plain))
                flushPending(o);
            o << "    " << edge << "\n";
        }
        return false;
    }

    // Whether VU1Interpreter's VI branch backup may be valid when the pair at pc
    // starts. Only J::recordBranchBackup sets it in compiled code (interpreter
    // fallbacks run single instructions; the interpreter's pair loop sets it),
    // and only for a lower instruction that writes VI and delays the next
    // branch's read. Anything entered other than from the pair before it
    // (jump entries, branch targets, call returns, the start) is in m_entries.
    bool branchBackupMaybeSet(uint32_t pc) const
    {
        if (m_entries.count(pc) || m_codeSize < 16u)
            return true;
        const Decoded prev = decode(pc >= 8u ? pc - 8u : m_codeSize - 8u);
        return (prev.lowerUsage.viWrite & 0xFFFEu) != 0u && prev.lowerUsage.delaysNextBranchRead;
    }

    void emitPair(std::ostringstream &o, uint32_t pc, const Decoded &d, Context ctx, History &h)
    {
        m_pairFlags = !m_flagless && (m_needFlags.empty() ? !m_skipsFlags : m_needFlags.count(pc) != 0u);
        const uint32_t k = h.index;
        char comment[96];
        std::snprintf(comment, sizeof(comment), "    // 0x%04x: %08x %08x\n", pc, d.upper, d.lower);
        o << comment << "    {\n";
        if (deferMarks())
            beginPairMarks(h);
        const std::string exitReturn = ctx == Context::BranchDelay
                                           ? "return J::exitInDelaySlot(vu, cyc, " + std::to_string(pc) + "u, taken, target);"
                                           : "return J::exitAt(vu, cyc, " + std::to_string(pc) + "u);";
        const std::string pendingStores = deferMarks() ? flushText() : std::string();
        const std::string exitCode = pendingStores.empty() ? exitReturn : "{" + pendingStores + " " + exitReturn + " }";
        if (!m_suppressBudget)
            o << "        if (J::atBudget(vu, cyc, budgetEnd)) " << exitCode << "\n";

        // Stall until operands are ready (calculatePairReadyCycle).
        std::ostringstream ready;
        for (const auto *usage : {&d.upperUsage, &d.lowerUsage})
        {
            for (uint32_t i = 0; i < usage->vfReadCount; ++i)
            {
                const uint32_t reg = usage->vfRead[i].reg, lanes = usage->vfRead[i].lanes;
                if (reg == 0u || lanes == 0u)
                    continue;
                bool mayStall = false;
                for (uint32_t c = 0; c < 4u; ++c)
                    if ((lanes & VU1Jit::lane(c)) && h.vf[reg][c] > k)
                        mayStall = true;
                if (!mayStall)
                    continue;
                // Lanes with a deferred mark read it from its local; the rest from memory.
                uint32_t memLanes = 0;
                std::set<std::string> terms;
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (!(lanes & VU1Jit::lane(c)))
                        continue;
                    const Pending &p = m_pendVf[reg][c];
                    if (deferMarks() && p.live)
                        terms.insert(p.var + " + " + std::to_string(p.latency) + "u");
                    else
                        memLanes |= VU1Jit::lane(c);
                }
                if (memLanes)
                    ready << " r = J::vf<" << reg << ", " << memLanes << ">(vu, r);";
                for (const auto &t : terms)
                    ready << " r = std::max<uint64_t>(r, " << t << ");";
            }
            for (uint32_t reg = 1; reg < 16u; ++reg)
                if ((usage->viRead & (1u << reg)) && h.vi[reg] > k)
                {
                    if (deferMarks() && m_pendVi[reg].live)
                        ready << " r = std::max<uint64_t>(r, " << m_pendVi[reg].var << " + " << m_pendVi[reg].latency << "u);";
                    else
                        ready << " r = J::vi<" << reg << ">(vu, r);";
                }
        }
        const auto &lu = d.lowerUsage;
        if (lu.pipeline == VU1Interpreter::PipelineFdiv || lu.waitQ)
            ready << " r = J::fdiv(vu, r);";
        if (lu.pipeline == VU1Interpreter::PipelineEfu)
            ready << " r = J::efuResource(vu, r);";
        if (lu.waitP)
            ready << " r = J::waitP(vu, r);";
        if (lu.pipeline == VU1Interpreter::PipelineXgkick)
            ready << " r = J::xgkick(vu, cyc, r);";
        if (!ready.str().empty())
            o << "        if (!J::stall(vu, cyc, budgetEnd, [&]() { uint64_t r = cyc;" << ready.str()
              << " return r; })) " << exitCode << "\n";

        uint32_t writtenVi = 0u;
        if (const uint32_t mask = lu.viWrite & 0xFFFEu)
        {
            writtenVi = static_cast<uint32_t>(__builtin_ctz(mask));
            o << "        const int32_t oldVi = S.vi[" << writtenVi << "];\n";
        }

        m_hist = &h;
        m_upperNorm = {};
        m_lowerNorm = {};
        if (d.iBit)
        {
            emitUpper(o, d.upper);
            o << "        S.i = J::N(J::f32(0x" << std::hex << d.lower << std::dec << "u));\n";
        }
        else if (d.upperVfShadowReg != 0u)
        {
            // The lower instruction reads the register the upper one writes and
            // must see its old value. Generated code names it as S.vf[reg], so
            // the lower code reads a copy taken before the upper runs (a write
            // of the lower to it is dropped: the upper's result wins, as when
            // the copy was written back over it). One copy instead of four (save,
            // keep the upper's result, restore, put the result back), each a
            // load of a just-stored register. Interpreter fallbacks read the
            // register file themselves, so those keep the old sequence.
            const unsigned reg = d.upperVfShadowReg;
            std::ostringstream lower;
            emitLower(lower, pc, d.lower, d.upper);
            std::string lowerText = lower.str();
            const std::string name = "S.vf[" + std::to_string(reg) + "]";
            // (A lower that can leave mid-pair keeps it too: the old value is
            // what the register holds at such an exit.)
            if (!localRegisters() && lowerText.find("execLower") == std::string::npos &&
                lowerText.find("vu.m_state") == std::string::npos && lowerText.find("return") == std::string::npos)
            {
                for (size_t at = lowerText.find(name); at != std::string::npos; at = lowerText.find(name, at))
                {
                    lowerText.replace(at, name.size(), "shadowVf");
                    at += 8u;
                }
                o << "        {\n            float shadowVf[4];\n            std::memcpy(shadowVf, " << name << ", 16);\n";
                emitUpper(o, d.upper);
                o << lowerText << "        }\n";
            }
            else
            {
                o << "        {\n            float oldVf[4], upperVf[4];\n            std::memcpy(oldVf, S.vf[" << reg
                  << "], 16);\n";
                emitUpper(o, d.upper);
                o << "            std::memcpy(upperVf, S.vf[" << reg << "], 16);\n            std::memcpy(S.vf[" << reg
                  << "], oldVf, 16);\n";
                o << lower.str();
                o << "            std::memcpy(S.vf[" << reg << "], upperVf, 16);\n        }\n";
            }
        }
        else
        {
            emitUpper(o, d.upper);
            emitLower(o, pc, d.lower, d.upper);
        }
        // A recorded branch backup is read only by the next pair, which clears
        // it: a pair entered only from the pair before it, when that pair
        // cannot record one, finds it clear already.
        if (branchBackupMaybeSet(pc))
            o << "        J::clearBranchBackup(vu);\n";
        if (writtenVi)
            o << "        S.vi[" << writtenVi << "] = static_cast<int16_t>(S.vi[" << writtenVi << "]);\n";

        // markPairWrites.
        const auto lw = lu.vfWrite;
        const auto &uu = d.upperUsage;
        if (deferMarks())
        {
            // The same order as the eager marks: lower, then upper (wins per lane).
            auto deferVf = [&](uint32_t reg, uint32_t lanes, uint32_t latency, char unit) {
                const std::string var = markVar(pc, unit);
                o << "        " << var << " = cyc;\n";
                for (uint32_t c = 0; c < 4u; ++c)
                    if (lanes & VU1Jit::lane(c))
                        m_pendVf[reg][c] = Pending{true, var, latency, m_pairCounter};
            };
            if (lw.reg != 0u && d.suppressedLowerVf != lw.reg)
                deferVf(lw.reg, lw.lanes, lu.vfLatency ? lu.vfLatency : lu.latency, 'l');
            if (uu.vfWrite.reg != 0u)
                deferVf(uu.vfWrite.reg, uu.vfWrite.lanes, uu.vfLatency ? uu.vfLatency : uu.latency, 'u');
            for (uint32_t reg = 1; reg < 16u; ++reg)
                if (lu.viWrite & (1u << reg))
                {
                    const std::string var = markVar(pc, 'i');
                    o << "        " << var << " = cyc;\n";
                    m_pendVi[reg] = Pending{true, var, unsigned(lu.viLatency ? lu.viLatency : lu.latency), m_pairCounter};
                }
            // ACC: ready one cycle on, i.e. by the next pair; never stored.
        }
        else
        {
            if (lw.reg != 0u && d.suppressedLowerVf != lw.reg)
                o << "        J::markVf<" << unsigned(lw.reg) << ", " << unsigned(lw.lanes) << ", "
                  << unsigned(lu.vfLatency ? lu.vfLatency : lu.latency) << ">(vu, cyc);\n";
            if (uu.vfWrite.reg != 0u)
                o << "        J::markVf<" << unsigned(uu.vfWrite.reg) << ", " << unsigned(uu.vfWrite.lanes) << ", "
                  << unsigned(uu.vfLatency ? uu.vfLatency : uu.latency) << ">(vu, cyc);\n";
            for (uint32_t reg = 1; reg < 16u; ++reg)
                if (lu.viWrite & (1u << reg))
                    o << "        J::markVi<" << reg << ", " << unsigned(lu.viLatency ? lu.viLatency : lu.latency) << ">(vu, cyc);\n";
            if (uu.accWrite)
                o << "        J::markAcc<" << unsigned(uu.accWrite) << ">(vu, cyc);\n";
        }
        if (lw.reg != 0u && d.suppressedLowerVf != lw.reg)
            for (uint32_t c = 0; c < 4u; ++c)
                if (lw.lanes & VU1Jit::lane(c))
                    h.vf[lw.reg][c] = k + (lu.vfLatency ? lu.vfLatency : lu.latency);
        if (uu.vfWrite.reg != 0u)
            for (uint32_t c = 0; c < 4u; ++c)
                if (uu.vfWrite.lanes & VU1Jit::lane(c))
                    h.vf[uu.vfWrite.reg][c] = k + (uu.vfLatency ? uu.vfLatency : uu.latency);
        for (uint32_t reg = 1; reg < 16u; ++reg)
            if (lu.viWrite & (1u << reg))
                h.vi[reg] = k + (lu.viLatency ? lu.viLatency : lu.latency);
        ++h.index;
        ++m_pairCounter;
        // Normalization state after the pair: lower write, then upper (which
        // wins on the same register).
        {
            bool before[32][4];
            std::memcpy(before, h.norm, sizeof(before));
            if (lw.reg != 0u && d.suppressedLowerVf != lw.reg)
            {
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (!(lw.lanes & VU1Jit::lane(c)))
                        continue;
                    if (m_lowerNorm.kind == 3 && m_lowerNorm.reg == lw.reg)
                        h.norm[lw.reg][c] = before[m_lowerNorm.source][c];
                    else if (m_lowerNorm.kind == 4 && m_lowerNorm.reg == lw.reg)
                        h.norm[lw.reg][c] = before[m_lowerNorm.source][(c + 1u) & 3u];
                    else
                        h.norm[lw.reg][c] = false;
                }
            }
            if (m_upperNorm.kind != 0)
            {
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    if (!(m_upperNorm.lanes & VU1Jit::lane(c)))
                        continue;
                    if (m_upperNorm.reg == 32u)
                        h.accNorm[c] = m_upperNorm.kind == 1;
                    else if (m_upperNorm.reg != 0u)
                        h.norm[m_upperNorm.reg][c] = m_upperNorm.kind == 1;
                }
            }
            for (bool &lane : h.norm[0])
                lane = true;
            m_hist = nullptr;
        }
        // The backup is only read by a branch executing right after this pair.
        if (writtenVi && lu.delaysNextBranchRead && nextMayBeBranch(pc, d, ctx))
            o << "        J::recordBranchBackup<" << writtenVi << ">(vu, oldVi);\n";
        if (writesVf0(d))
            o << "        S.vf[0][0] = 0.0f; S.vf[0][1] = 0.0f; S.vf[0][2] = 0.0f; S.vf[0][3] = 1.0f;\n";

        // pc and program end (no D/T bits in compiled programs).
        // state.pc is only observed when leaving compiled code; exits set it.
        const uint32_t next = nextPc(pc);
        if (ctx == Context::EbitDelay)
            o << "        S.pc = " << next << "u;\n";
        if (ctx == Context::Normal && d.eBit)
            o << "        S.ebit = true;\n";
        o << (m_eagerFlags ? "        J::endCycleEagerFlags(vu, cyc);\n    }\n" : "        J::endCycle(vu, cyc);\n    }\n");
    }

    // Whether the pair writes VF0 (which then has to be restored).
    bool writesVf0(const Decoded &d) const
    {
        if (m_upperNorm.kind != 0 && m_upperNorm.reg == 0u)
            return true;
        if (d.iBit || d.lower == 0u || d.lower == 0x8000033Cu || FT(d.lower) != 0u)
            return false;
        const uint32_t op = (d.lower >> 25) & 0x7Fu;
        if (op == 0x00u) // LQ
            return true;
        if (op != 0x40u || (d.lower & 0x3Cu) != 0x3Cu)
            return false;
        const uint32_t funct2 = (d.lower & 3u) | ((d.lower >> 4) & 0x7Cu);
        // MOVE MR32 LQI LQD MFIR RNEXT RGET MFP
        return funct2 == 0x30u || funct2 == 0x31u || funct2 == 0x34u || funct2 == 0x36u || funct2 == 0x3Du ||
               funct2 == 0x40u || funct2 == 0x41u || funct2 == 0x64u;
    }

    // Whether a branch can execute right after this pair.
    bool nextMayBeBranch(uint32_t pc, const Decoded &d, Context ctx) const
    {
        if (ctx == Context::BranchDelay)
            return true; // jump targets are unknown here; stay conservative
        if (d.eBit || ctx == Context::EbitDelay)
            return false;
        return isBranch(decode(nextPc(pc)));
    }

    // --------------------------------------------------------------- upper

    std::string vfOperand(uint32_t reg, uint32_t c) const
    {
        const std::string raw = "S.vf[" + std::to_string(reg) + "][" + std::to_string(c) + "]";
        return (m_hist && m_hist->norm[reg][c]) ? raw : "J::N(" + raw + ")";
    }
    std::string vs(uint32_t fs, uint32_t c) const { return vfOperand(fs, c); }
    std::string vt(uint32_t ft, uint32_t c) const { return vfOperand(ft, c); }
    std::string accv(uint32_t c) const
    {
        const std::string raw = "S.acc[" + std::to_string(c) + "]";
        return (m_hist && m_hist->accNorm[c]) ? raw : "J::N(" + raw + ")";
    }

    void emitUpper(std::ostringstream &o, uint32_t instr)
    {
        const uint32_t op = instr & 0x3Fu;
        const uint32_t dest = DEST(instr), fs = FS(instr), ft = FT(instr), fd = FD(instr);
        enum Kind
        {
            Add,
            Sub,
            Madd,
            Msub,
            Mul,
            Max,
            Mini,
            OpMsub,
            OpMula,
            Itof,
            Ftoi,
            Abs,
            Nop,
            Fallback
        };
        Kind kind = Fallback;
        std::string other;   // second operand per lane ("" -> vector vt)
        bool bcOperand = false;
        uint32_t bc = 0;
        bool toAcc = false;
        uint32_t scaleIndex = 0;

        if (op < 0x3Cu)
        {
            if (op <= 0x1Bu && !(op >= 0x10u && op <= 0x17u))
            {
                bcOperand = true;
                bc = op & 3u;
                const uint32_t group = op >> 2;
                kind = group == 0 ? Add : group == 1 ? Sub : group == 2 ? Madd : group == 3 ? Msub : Mul;
            }
            else if (op >= 0x10u && op <= 0x17u)
            {
                bcOperand = true;
                bc = op & 3u;
                kind = op <= 0x13u ? Max : Mini;
            }
            else
            {
                switch (op)
                {
                case 0x1Cu: kind = Mul; other = "q"; break;
                case 0x1Du: kind = Max; other = "i"; break;
                case 0x1Eu: kind = Mul; other = "i"; break;
                case 0x1Fu: kind = Mini; other = "i"; break;
                case 0x20u: kind = Add; other = "q"; break;
                case 0x21u: kind = Madd; other = "q"; break;
                case 0x22u: kind = Add; other = "i"; break;
                case 0x23u: kind = Madd; other = "i"; break;
                case 0x24u: kind = Sub; other = "q"; break;
                case 0x25u: kind = Msub; other = "q"; break;
                case 0x26u: kind = Sub; other = "i"; break;
                case 0x27u: kind = Msub; other = "i"; break;
                case 0x28u: kind = Add; break;
                case 0x29u: kind = Madd; break;
                case 0x2Au: kind = Mul; break;
                case 0x2Bu: kind = Max; break;
                case 0x2Cu: kind = Sub; break;
                case 0x2Du: kind = Msub; break;
                case 0x2Eu: kind = OpMsub; break;
                case 0x2Fu: kind = Mini; break;
                default: kind = Fallback; break;
                }
            }
        }
        else
        {
            const uint32_t sp = (instr & 3u) | ((instr >> 4) & 0x7Cu);
            toAcc = true;
            if (sp <= 0x0Fu || (sp >= 0x18u && sp <= 0x1Bu))
            {
                bcOperand = true;
                bc = sp & 3u;
                const uint32_t group = sp >> 2;
                kind = group == 0 ? Add : group == 1 ? Sub : group == 2 ? Madd : group == 3 ? Msub : Mul;
            }
            else
            {
                switch (sp)
                {
                case 0x10u: case 0x11u: case 0x12u: case 0x13u: kind = Itof; scaleIndex = sp & 3u; toAcc = false; break;
                case 0x14u: case 0x15u: case 0x16u: case 0x17u: kind = Ftoi; scaleIndex = sp & 3u; toAcc = false; break;
                case 0x1Cu: kind = Mul; other = "q"; break;
                case 0x1Du: kind = Abs; toAcc = false; break;
                case 0x1Eu: kind = Mul; other = "i"; break;
                case 0x20u: kind = Add; other = "q"; break;
                case 0x21u: kind = Madd; other = "q"; break;
                case 0x22u: kind = Add; other = "i"; break;
                case 0x23u: kind = Madd; other = "i"; break;
                case 0x24u: kind = Sub; other = "q"; break;
                case 0x25u: kind = Msub; other = "q"; break;
                case 0x26u: kind = Sub; other = "i"; break;
                case 0x27u: kind = Msub; other = "i"; break;
                case 0x28u: kind = Add; break;
                case 0x29u: kind = Madd; break;
                case 0x2Au: kind = Mul; break;
                case 0x2Cu: kind = Sub; break;
                case 0x2Du: kind = Msub; break;
                case 0x2Eu: kind = OpMula; break;
                case 0x2Fu: case 0x30u: kind = Nop; break;
                case 0x1Fu:
                    o << "        J::clip(vu, cyc, S.vf[" << fs << "], S.vf[" << ft << "]);\n";
                    return;
                default: kind = Fallback; break;
                }
            }
        }

        if (kind == Nop)
            return;
        if (kind == Fallback)
        {
            o << "        J::execUpper(vu, cyc, 0x" << std::hex << instr << std::dec << "u);\n";
            m_upperNorm = {fd, 0xFu, 2, 0}; // (reserved ops are refused; be conservative)
            return;
        }
        m_upperNorm = {toAcc ? 32u : ((kind == Itof || kind == Ftoi || kind == Abs) ? ft : fd), dest,
                       kind == Ftoi ? 2 : 1, 0};

        if (kind == Itof || kind == Ftoi || kind == Abs)
        {
            // Four-lane conversions; ITOF reads raw integer bits.
            static const char *itofDiv[4] = {"1.0f", "16.0f", "4096.0f", "32768.0f"};
            static const char *ftoiScale4[4] = {"1.0f", "16.0f", "4096.0f", "32768.0f"};
            const std::string raw = "J::load4(S.vf[" + std::to_string(fs) + "])";
            bool norm = m_hist != nullptr;
            for (uint32_t c = 0; c < 4u && norm; ++c)
                if ((dest & VU1Jit::lane(c)) && !m_hist->norm[fs][c])
                    norm = false;
            const std::string value = norm ? raw : "J::N4(" + raw + ")";
            std::string expr = kind == Itof   ? "J::itof4(" + raw + ", " + itofDiv[scaleIndex] + ")"
                               : kind == Ftoi ? "J::ftoi4(" + value + ", " + ftoiScale4[scaleIndex] + ")"
                                              : "J::abs4(" + value + ")";
            o << "        J::store4<" << dest << ">(S.vf[" << ft << "], " << expr << ");\n";
            m_upperNorm = {ft, dest, kind == Ftoi ? 2 : 1, 0};
            return;
        }
        if (kind == Add || kind == Sub || kind == Mul || kind == Madd || kind == Msub || kind == Max || kind == Mini ||
            kind == OpMsub || kind == OpMula)
        {
            emitUpperSimd(o, instr, kind == Add ? 0 : kind == Sub ? 1 : kind == Mul ? 2 : kind == Madd ? 3 : kind == Msub ? 4
                                                    : kind == Max ? 5 : kind == Mini ? 6 : kind == OpMsub ? 7 : 8,
                          bcOperand, bc, other, toAcc);
            return;
        }

        auto operand = [&](uint32_t c) -> std::string
        {
            if (bcOperand)
                return "bc";
            if (other == "q")
                return "J::N(S.q)";
            if (other == "i")
                return "J::N(S.i)";
            return vt(ft, c);
        };

        o << "        {\n";
        if (bcOperand)
            o << "            const float bc = " << vt(ft, bc) << ";\n";
        o << "            float r[4];\n";
        const bool productSum = kind == Madd || kind == Msub || kind == OpMsub;
        if (productSum)
            o << "            uint32_t xs = 0u;\n";
        o << "            uint32_t ez = 0u;\n";
        static constexpr uint32_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint32_t crossRight[4] = {2u, 0u, 1u, 3u};
        static const char *itofScale[4] = {"", " / 16.0f", " / 4096.0f", " / 32768.0f"};
        static const char *ftoiScale[4] = {"1.0f", "16.0f", "4096.0f", "32768.0f"};
        for (uint32_t c = 0; c < 4u; ++c)
        {
            if (!(dest & VU1Jit::lane(c)))
                continue;
            const std::string rc = "r[" + std::to_string(c) + "]";
            switch (kind)
            {
            case Add: o << "            " << rc << " = " << vs(fs, c) << " + " << operand(c) << "; ez |= " << (1u << c) << "u;\n"; break;
            case Sub: o << "            " << rc << " = " << vs(fs, c) << " - " << operand(c) << "; ez |= " << (1u << c) << "u;\n"; break;
            case Mul:
                o << "            { const float a = " << vs(fs, c) << ", b = " << operand(c) << "; " << rc
                  << " = a * b; if (a == 0.0f || b == 0.0f) ez |= " << (1u << c) << "u; }\n";
                break;
            case Madd:
            case Msub:
                // A zero product leaves acc unchanged exactly, so a zero result is exact.
                o << "            { const float a = " << vs(fs, c) << ", b = " << operand(c) << "; " << rc << " = "
                  << accv(c) << (kind == Madd ? " + " : " - ") << "a * b; xs |= J::productFlags(a, b); if (a == 0.0f || b == 0.0f) ez |= "
                  << (1u << c) << "u; }\n";
                break;
            case Max:
            case Mini:
                o << "            { const float a = " << vs(fs, c) << ", b = " << operand(c) << "; " << rc << " = (a "
                  << (kind == Max ? ">" : "<") << " b) ? a : b; }\n";
                break;
            case OpMsub:
                if (c == 3u)
                    o << "            r[3] = 0.0f; ez |= 8u; xs |= J::productFlags(" << vs(fs, 3) << ", " << vt(ft, 3) << ");\n";
                else
                    o << "            { const float a = " << vs(fs, crossLeft[c]) << ", b = " << vt(ft, crossRight[c])
                      << "; " << rc << " = " << accv(c) << " - a * b; xs |= J::productFlags(a, b); if (a == 0.0f || b == 0.0f) ez |= "
                      << (1u << c) << "u; }\n";
                break;
            case OpMula:
                if (c == 3u)
                    o << "            r[3] = 0.0f; ez |= 8u;\n";
                else
                    o << "            { const float a = " << vs(fs, crossLeft[c]) << ", b = " << vt(ft, crossRight[c]) << "; " << rc
                      << " = a * b; if (a == 0.0f || b == 0.0f) ez |= " << (1u << c) << "u; }\n";
                break;
            case Itof:
                o << "            { int32_t iv; std::memcpy(&iv, &S.vf[" << fs << "][" << c << "], 4); " << rc
                  << " = static_cast<float>(iv)" << itofScale[scaleIndex] << "; }\n";
                break;
            case Ftoi:
                o << "            { const int32_t iv = J::floatToInt(" << vs(fs, c) << ", " << ftoiScale[scaleIndex]
                  << "); std::memcpy(&" << rc << ", &iv, 4); }\n";
                break;
            case Abs: o << "            " << rc << " = std::fabs(" << vs(fs, c) << ");\n"; break;
            default: break;
            }
        }
        const bool flags = kind == Add || kind == Sub || kind == Mul || kind == Madd || kind == Msub || kind == OpMsub ||
                           kind == OpMula;
        const std::string dst = toAcc ? "S.acc" : (kind == Itof || kind == Ftoi || kind == Abs) ? "S.vf[" + std::to_string(ft) + "]"
                                                                                                  : "S.vf[" + std::to_string(fd) + "]";
        if (flags)
            o << "            J::fmacFinish<" << dest << (m_pairFlags ? "" : ", false") << ">(vu, cyc, 0x" << std::hex << instr
              << std::dec << "u, r, " << dst << ", " << (productSum && m_pairFlags ? "xs" : "0u") << ", ez);\n";
        else
            o << "            J::applyDest<" << dest << ">(" << dst << ", r);\n";
        o << "        }\n";
    }

    // Four-lane SSE2 form of the FMAC arithmetic. op: 0 add, 1 sub, 2 mul,
    // 3 madd, 4 msub, 5 max, 6 mini, 7 opmsub, 8 opmula.
    void emitUpperSimd(std::ostringstream &o, uint32_t instr, int op, bool bcOperand, uint32_t bc, const std::string &other,
                       bool toAcc)
    {
        const uint32_t dest = DEST(instr), fs = FS(instr), ft = FT(instr), fd = FD(instr);
        const bool cross = op == 7 || op == 8;
        auto allNorm = [&](uint32_t reg, uint32_t lanes) -> bool
        {
            if (!m_hist)
                return false;
            for (uint32_t c = 0; c < 4u; ++c)
                if ((lanes & VU1Jit::lane(c)) && !m_hist->norm[reg][c])
                    return false;
            return true;
        };
        auto vector = [&](uint32_t reg) -> std::string
        {
            const std::string load = "J::load4(S.vf[" + std::to_string(reg) + "])";
            return allNorm(reg, cross ? 0xFu : dest) ? load : "J::N4(" + load + ")";
        };
        std::string b;
        if (bcOperand)
            b = "_mm_set1_ps(" + vt(ft, bc) + ")";
        else if (other == "q")
            b = "_mm_set1_ps(J::N(S.q))";
        else if (other == "i")
            b = "_mm_set1_ps(J::N(S.i))";
        else
            b = vector(ft);
        o << "        {\n            const __m128 a0 = " << vector(fs) << ";\n            const __m128 b0 = " << b << ";\n";
        if (cross)
            o << "            const __m128 a = _mm_shuffle_ps(a0, a0, _MM_SHUFFLE(3, 0, 2, 1));\n"
                 "            const __m128 b = _mm_shuffle_ps(b0, b0, _MM_SHUFFLE(3, 1, 0, 2));\n";
        else
            o << "            const __m128 a = a0, b = b0;\n";
        if (op == 3 || op == 4 || op == 7)
        {
            bool accNorm = m_hist != nullptr;
            for (uint32_t c = 0; c < 4u && accNorm; ++c)
                if ((dest & VU1Jit::lane(c)) && !m_hist->accNorm[c])
                    accNorm = false;
            o << "            const __m128 acc = " << (accNorm ? "J::load4(S.acc)" : "J::N4(J::load4(S.acc))") << ";\n";
        }
        static const char *exprs[9] = {"_mm_add_ps(a, b)", "_mm_sub_ps(a, b)", "_mm_mul_ps(a, b)",
                                       "_mm_add_ps(acc, _mm_mul_ps(a, b))", "_mm_sub_ps(acc, _mm_mul_ps(a, b))",
                                       "_mm_max_ps(a, b)", "_mm_min_ps(a, b)", "_mm_sub_ps(acc, _mm_mul_ps(a, b))",
                                       "_mm_mul_ps(a, b)"};
        o << "            __m128 r = " << exprs[op] << ";\n";
        if (cross) // w is 0
            o << "            r = _mm_and_ps(r, _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1)));\n";
        const std::string dst = toAcc ? "S.acc" : "S.vf[" + std::to_string(fd) + "]";
        if (op == 5 || op == 6)
        {
            o << "            J::store4<" << dest << ">(" << dst << ", r);\n        }\n";
            m_upperNorm = {toAcc ? 32u : fd, dest, 1, 0};
            return;
        }
        // Exactly-known zeros: sums always, products when an operand is zero.
        std::string ez = op <= 1 ? "15" : "J::zeroOperands(a, b)";
        if (cross)
            ez += " | 8";
        const bool productSum = op == 3 || op == 4 || op == 7;
        o << "            J::fmac4<" << dest << (m_pairFlags ? "" : ", false") << ">(vu, cyc, 0x" << std::hex << instr << std::dec
          << "u, r, " << dst << ", "
          << (productSum && m_pairFlags ? "J::productFlags4<" + std::to_string(dest) + ">(a, b)" : std::string("0u")) << ", " << ez
          << ");\n        }\n";
        m_upperNorm = {toAcc ? 32u : fd, dest, 1, 0};
    }

    // --------------------------------------------------------------- lower

    void fallbackLower(std::ostringstream &o, uint32_t instr, uint32_t upper)
    {
        o << "        J::execLower(vu, cyc, 0x" << std::hex << instr << "u, 0x" << upper << std::dec << "u);\n";
    }

    void emitLower(std::ostringstream &o, uint32_t pc, uint32_t instr, uint32_t upper)
    {
        if (instr == 0u || instr == 0x8000033Cu)
            return;
        const uint32_t op = (instr >> 25) & 0x7Fu;
        const uint32_t dest = (instr >> 21) & 0xFu;
        const int32_t imm = IMM11(instr);
        const uint32_t vfT = FT(instr), vfS = FS(instr), viT = VIT(instr), viS = VIS(instr), viD = VID(instr);
        const uint32_t branchTarget = (pc + 8u + static_cast<uint32_t>(imm * 8)) & 0x3FFFu;
        auto addr = [&](const std::string &base) -> std::string
        {
            return "uint32_t a = (" + base + ") * 16u; a &= vuDataMask;";
        };
        auto load = [&](const std::string &base, uint32_t reg)
        {
            o << "        { " << addr(base) << " if (a + 16u <= vuDataSize) { float t[4]; std::memcpy(t, vuData + a, 16); J::applyDest<"
              << dest << ">(S.vf[" << reg << "], t); } }\n";
        };
        auto storeVf = [&](const std::string &base, uint32_t reg)
        {
            o << "        { " << addr(base) << " if (a + 16u <= vuDataSize) { uint32_t w[4]; std::memcpy(w, S.vf[" << reg
              << "], 16); J::store(vu, cyc, a, w, " << dest << "u); } }\n";
        };
        const std::string imm11 = std::to_string(imm);
        switch (op)
        {
        case 0x00u: // LQ
            load("static_cast<uint32_t>(static_cast<int32_t>(S.vi[" + std::to_string(viS) + "] + (" + imm11 + ")))", vfT);
            return;
        case 0x01u: // SQ
            storeVf("static_cast<uint32_t>(static_cast<int32_t>(S.vi[" + std::to_string(viT) + "] + (" + imm11 + ")))", vfS);
            return;
        case 0x04u: // ILW
        {
            const uint32_t comp = (dest & 8u) ? 0u : (dest & 4u) ? 1u : (dest & 2u) ? 2u : 3u;
            o << "        { " << addr("static_cast<uint32_t>(static_cast<int32_t>(S.vi[" + std::to_string(viS) + "] + (" + imm11 + ")))")
              << " if (a + 16u <= vuDataSize) { uint32_t v; std::memcpy(&v, vuData + a + " << comp * 4u << ", 4);";
            if (viT != 0u)
                o << " S.vi[" << viT << "] = static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFFu));";
            o << " (void)v; } }\n";
            return;
        }
        case 0x05u: // ISW
            o << "        { " << addr("static_cast<uint32_t>(static_cast<int32_t>(S.vi[" + std::to_string(viS) + "] + (" + imm11 + ")))")
              << " if (a + 16u <= vuDataSize) { const uint32_t v = static_cast<uint16_t>(S.vi[" << viT
              << "] & 0xFFFF); const uint32_t w[4] = {v, v, v, v}; J::store(vu, cyc, a, w, " << dest << "u); } }\n";
            return;
        case 0x08u: // IADDIU
        case 0x09u: // ISUBIU
        {
            const int32_t imm15 = static_cast<int16_t>(static_cast<int16_t>(instr & 0x7FFu) | ((instr >> 10) & 0x7800u));
            if (viT != 0u)
                o << "        S.vi[" << viT << "] = static_cast<int16_t>(S.vi[" << viS << "] " << (op == 0x08u ? "+" : "-")
                  << " (" << imm15 << "));\n";
            return;
        }
        case 0x10u:
            o << "        J::syncFlags(vu, cyc);\n";
            o << "        S.vi[1] = ((S.clip & 0xFFFFFFu) == " << (instr & 0xFFFFFFu) << "u) ? 1 : 0;\n";
            return;
        case 0x12u:
            o << "        J::syncFlags(vu, cyc);\n";
            o << "        S.vi[1] = ((S.clip & " << (instr & 0xFFFFFFu) << "u) != 0u) ? 1 : 0;\n";
            return;
        case 0x13u:
            o << "        J::syncFlags(vu, cyc);\n";
            o << "        S.vi[1] = ((S.clip | " << (instr & 0xFFFFFFu) << "u) == 0xFFFFFFu) ? 1 : 0;\n";
            return;
        case 0x14u:
        case 0x16u:
        case 0x17u:
        {
            const uint32_t imm12 = (((instr >> 21) & 1u) << 11) | (instr & 0x7FFu);
            if (viT == 0u)
                return;
            o << "        J::syncFlags(vu, cyc);\n";
            if (op == 0x14u)
                o << "        S.vi[" << viT << "] = ((S.status & 0xFFFu) == " << imm12 << "u) ? 1 : 0;\n";
            else
                o << "        S.vi[" << viT << "] = static_cast<int32_t>((S.status & 0xFFFu) " << (op == 0x16u ? "&" : "|")
                  << " " << imm12 << "u);\n";
            return;
        }
        case 0x18u:
            o << "        J::syncFlags(vu, cyc);\n";
            if (viT != 0u)
                o << "        S.vi[" << viT << "] = ((S.mac & 0xFFFFu) == static_cast<uint32_t>(static_cast<uint16_t>(S.vi[" << viS
                  << "]))) ? 1 : 0;\n";
            return;
        case 0x1Au:
        case 0x1Bu:
            o << "        J::syncFlags(vu, cyc);\n";
            if (viT != 0u)
                o << "        S.vi[" << viT << "] = static_cast<int32_t>(S.mac " << (op == 0x1Au ? "&" : "|")
                  << " static_cast<uint32_t>(static_cast<uint16_t>(S.vi[" << viS << "])));\n";
            return;
        case 0x1Cu:
            o << "        J::syncFlags(vu, cyc);\n";
            if (viT != 0u)
                o << "        S.vi[" << viT << "] = static_cast<int32_t>(S.clip & 0x0FFFu);\n";
            return;
        case 0x20u: // B
            o << "        taken = true; target = " << branchTarget << "u;\n";
            return;
        case 0x21u: // BAL
            if (viT != 0u)
                o << "        S.vi[" << viT << "] = " << (pc + 16u) / 8u << ";\n";
            o << "        taken = true; target = " << branchTarget << "u;\n";
            return;
        case 0x24u: // JR
        case 0x25u: // JALR
            o << "        target = (static_cast<uint32_t>(static_cast<uint16_t>(J::branchVi<" << viS << ">(vu))) * 8u) & 0x3FFFu; taken = true;\n";
            if (op == 0x25u && viT != 0u)
                o << "        S.vi[" << viT << "] = " << (pc + 16u) / 8u << ";\n";
            return;
        case 0x28u:
        case 0x29u:
            o << "        if (static_cast<int16_t>(J::branchVi<" << viS << ">(vu)) " << (op == 0x28u ? "==" : "!=")
              << " static_cast<int16_t>(J::branchVi<" << viT << ">(vu))) { taken = true; target = " << branchTarget << "u; }\n";
            return;
        case 0x2Cu:
        case 0x2Du:
        case 0x2Eu:
        case 0x2Fu:
        {
            static const char *cmp[4] = {"< 0", "> 0", "<= 0", ">= 0"};
            o << "        if (static_cast<int16_t>(J::branchVi<" << viS << ">(vu)) " << cmp[op - 0x2Cu]
              << ") { taken = true; target = " << branchTarget << "u; }\n";
            return;
        }
        case 0x40u:
            break;
        default:
            fallbackLower(o, instr, upper);
            return;
        }

        const uint32_t funct = instr & 0x3Fu;
        switch (funct)
        {
        case 0x30u:
        case 0x31u:
            if (viD != 0u)
                o << "        S.vi[" << viD << "] = static_cast<int16_t>(S.vi[" << viS << "] " << (funct == 0x30u ? "+" : "-")
                  << " S.vi[" << viT << "]);\n";
            return;
        case 0x32u:
        {
            const int32_t imm5 = static_cast<int32_t>(((instr >> 6) & 0x1Fu) << 27) >> 27;
            if (viT != 0u)
                o << "        S.vi[" << viT << "] = static_cast<int16_t>(S.vi[" << viS << "] + (" << imm5 << "));\n";
            return;
        }
        case 0x34u:
        case 0x35u:
            if (viD != 0u)
                o << "        S.vi[" << viD << "] = S.vi[" << viS << "] " << (funct == 0x34u ? "&" : "|") << " S.vi[" << viT << "];\n";
            return;
        case 0x3Cu:
        case 0x3Du:
        case 0x3Eu:
        case 0x3Fu:
            break;
        default:
            fallbackLower(o, instr, upper);
            return;
        }

        const uint32_t funct2 = (instr & 3u) | ((instr >> 4) & 0x7Cu);
        switch (funct2)
        {
        case 0x30u: // MOVE
            m_lowerNorm = {vfT, dest, 3, vfS};
            o << "        { float t[4]; std::memcpy(t, S.vf[" << vfS << "], 16); J::applyDest<" << dest << ">(S.vf[" << vfT
              << "], t); }\n";
            return;
        case 0x31u: // MR32
            m_lowerNorm = {vfT, dest, 4, vfS};
            o << "        { const float t[4] = {S.vf[" << vfS << "][1], S.vf[" << vfS << "][2], S.vf[" << vfS << "][3], S.vf[" << vfS
              << "][0]}; J::applyDest<" << dest << ">(S.vf[" << vfT << "], t); }\n";
            return;
        case 0x34u: // LQI
            load("static_cast<uint32_t>(static_cast<uint16_t>(S.vi[" + std::to_string(viS) + "]))", vfT);
            if (viS != 0u)
                o << "        S.vi[" << viS << "] = static_cast<int16_t>(S.vi[" << viS << "] + 1);\n";
            return;
        case 0x35u: // SQI
            storeVf("static_cast<uint32_t>(static_cast<uint16_t>(S.vi[" + std::to_string(viT) + "]))", vfS);
            if (viT != 0u)
                o << "        S.vi[" << viT << "] = static_cast<int16_t>(S.vi[" << viT << "] + 1);\n";
            return;
        case 0x36u: // LQD
            if (viS != 0u)
                o << "        S.vi[" << viS << "] = static_cast<int16_t>(S.vi[" << viS << "] - 1);\n";
            load("static_cast<uint32_t>(static_cast<uint16_t>(S.vi[" + std::to_string(viS) + "]))", vfT);
            return;
        case 0x37u: // SQD
            if (viT != 0u)
                o << "        S.vi[" << viT << "] = static_cast<int16_t>(S.vi[" << viT << "] - 1);\n";
            storeVf("static_cast<uint32_t>(static_cast<uint16_t>(S.vi[" + std::to_string(viT) + "]))", vfS);
            return;
        case 0x38u: // DIV
        case 0x3Au: // RSQRT
        {
            const uint32_t fsf = (instr >> 21) & 3u, ftf = (instr >> 23) & 3u;
            o << "        J::" << (funct2 == 0x38u ? "div" : "rsqrt") << "(vu, cyc, J::N(S.vf[" << vfS << "][" << fsf
              << "]), J::N(S.vf[" << vfT << "][" << ftf << "]));\n";
            return;
        }
        case 0x39u: // SQRT
            o << "        J::sqrt(vu, cyc, J::N(S.vf[" << vfT << "][" << ((instr >> 23) & 3u) << "]));\n";
            return;
        case 0x3Bu: // WAITQ
        case 0x7Bu: // WAITP
            return;
        case 0x3Cu: // MTIR
            if (viT != 0u)
                o << "        { uint32_t v; std::memcpy(&v, &S.vf[" << vfS << "][" << ((instr >> 21) & 3u) << "], 4); S.vi[" << viT
                  << "] = static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFFu)); }\n";
            return;
        case 0x3Du: // MFIR
            o << "        { const int32_t v = static_cast<int16_t>(S.vi[" << viS << "] & 0xFFFF); float t[4]; std::memcpy(&t[0], &v, 4); t[1] = t[0]; t[2] = t[0]; t[3] = t[0]; J::applyDest<"
              << dest << ">(S.vf[" << vfT << "], t); }\n";
            return;
        case 0x64u: // MFP
            o << "        { const float t[4] = {S.p, S.p, S.p, S.p}; J::applyDest<" << dest << ">(S.vf[" << vfT << "], t); }\n";
            return;
        case 0x68u: // XTOP
        case 0x69u: // XITOP
            if (viT != 0u)
                o << "        S.vi[" << viT << "] = static_cast<int32_t>(S." << (funct2 == 0x68u ? "top" : "itop") << " & 0x3FFu);\n";
            return;
        default:
            fallbackLower(o, instr, upper);
            return;
        }
    }
};

namespace
{
    std::set<uint32_t> *g_jumpTargets = nullptr;
    void recordJump(uint32_t target)
    {
        if (g_jumpTargets)
            g_jumpTargets->insert(target);
    }

    struct Program
    {
        uint32_t startPC = 0;
        uint32_t codeSize = PS2_VU1_CODE_SIZE;
        std::vector<uint8_t> code;
        std::set<uint32_t> jumps;
    };
}

int main(int argc, char **argv)
{
    // vu1_recomp <outDir> [--elf <game ELF> --layout <layout.txt>] [recording.bin...]
    // --elf/--layout: compile the microcode the game uploads straight from its ELF
    // (the layout says which bytes go to which VU address), so a build needs no
    // recordings for the programs the table covers.
    std::string elfPath, layoutPath;
    std::vector<char *> args = {argv[0]};
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--elf") == 0 && i + 1 < argc)
            elfPath = argv[++i];
        else if (std::strcmp(argv[i], "--layout") == 0 && i + 1 < argc)
            layoutPath = argv[++i];
        else
            args.push_back(argv[i]);
    }
    argc = static_cast<int>(args.size());
    argv = args.data();
    if (argc < 2 || (argc < 3 && elfPath.empty()))
    {
        std::fprintf(stderr, "usage: %s <outDir> [--elf <elf> --layout <layout.txt>] [capture.bin...]\n", argv[0]);
        return 2;
    }
    // Replay every captured MSCAL through the interpreter to learn the
    // JR/JALR targets each program takes (jump tables in VU data memory).
    PS2Memory memory;
    if (!memory.initialize())
        return 1;
    GS gs;
    memory.setGifPacketCallback([](const uint8_t *, uint32_t) {});
    VU1Interpreter vu1(VU1Interpreter::Unit::VU1);
    VU1Interpreter vu0(VU1Interpreter::Unit::VU0);
    g_ps2Vu1JumpTraceHook = recordJump;

    // One group per (program, whole code image): the code at a program's
    // jump targets depends on what else is loaded.
    std::map<std::pair<uint64_t, uint64_t>, Program> programs;
    std::vector<uint8_t> dataAfter(PS2_VU1_DATA_SIZE);
    for (int arg = 2; arg < argc; ++arg)
    {
        FILE *f = std::fopen(argv[arg], "rb");
        if (!f)
        {
            std::fprintf(stderr, "can't open %s\n", argv[arg]);
            return 1;
        }
        size_t records = 0;
        // A capture file holds one unit: 'CVU1' (16 KB code/data) or 'CVU0'
        // (4 KB). VU0 programs wrap at 4 KB, so the recompiler needs the size.
        bool vu0File = false;
        uint32_t codeSize = PS2_VU1_CODE_SIZE;
        uint32_t dataSize = PS2_VU1_DATA_SIZE;
        for (;;)
        {
            uint32_t header[4];
            VU1State before{}, after{};
            if (std::fread(header, sizeof(header), 1, f) != 1)
                break;
            if (header[0] == 0x30555643u) // 'CVU0'
            {
                vu0File = true;
                codeSize = PS2_VU0_CODE_SIZE;
                dataSize = PS2_VU0_DATA_SIZE;
            }
            else if (header[0] == 0x31555643u) // 'CVU1'
            {
                vu0File = false;
                codeSize = PS2_VU1_CODE_SIZE;
                dataSize = PS2_VU1_DATA_SIZE;
            }
            else
            {
                std::fprintf(stderr, "bad record magic\n");
                return 1;
            }
            uint8_t *code = vu0File ? memory.getVU0Code() : memory.getVU1Code();
            uint8_t *data = vu0File ? memory.getVU0Data() : memory.getVU1Data();
            if (std::fread(&before, sizeof(before), 1, f) != 1 ||
                std::fread(code, 1, codeSize, f) != codeSize ||
                std::fread(data, 1, dataSize, f) != dataSize ||
                std::fread(&after, sizeof(after), 1, f) != 1 ||
                std::fread(dataAfter.data(), 1, dataSize, f) != dataSize)
                break;
            ++records;
            if (vu0File)
                memory.markVU0CodeModified();
            else
                memory.markVU1CodeModified();
            const uint32_t startPC = header[1] & (vu0File ? 0xFF8u : 0x3FF8u);
            const uint64_t key = ps2Vu1ProgramKey(code, codeSize, startPC);
            uint64_t imageHash = 1469598103934665603ull;
            for (uint32_t i = 0; i < codeSize; ++i)
                imageHash = (imageHash ^ code[i]) * 1099511628211ull;
            Program &program = programs[{key, imageHash}];
            if (program.code.empty())
            {
                program.startPC = startPC;
                program.codeSize = codeSize;
                program.code.assign(code, code + codeSize);
            }
            g_jumpTargets = &program.jumps;
            VU1Interpreter &vu = vu0File ? vu0 : vu1;
            vu.state() = before;
            vu.execute(code, codeSize, data, dataSize, gs, &memory, header[1], header[2], header[3], 65536);
            g_jumpTargets = nullptr;
        }
        std::fclose(f);
        std::fprintf(stderr, "%s: %zu records\n", argv[arg], records);
    }

    struct Variant
    {
        uint64_t baseKey;
        std::vector<uint32_t> roots;
        std::string text;
        bool flagless = false;
        uint32_t regionStart = 0, regionEnd = 0, codeSize = 0, delayEnd = 0; // regions only
        std::vector<uint32_t> entries;                                       // regions only, sorted
        std::vector<uint64_t> entryKeys;                                     // per entry
        std::vector<uint32_t> cuts;
    };
    std::map<uint64_t, Variant> generated; // by full key
    size_t skipped = 0;
    // Each recorded program three ways. As recorded: the program with the code at
    // every jump target it took, the fastest when that whole combination is loaded.
    // Without its jump targets, so it still matches when the code beside it is
    // different (a JR then leaves compiled code). And each jump target on its own,
    // keyed by its own code only, which the runtime chains to after that JR. The
    // game swaps the code at its jump targets per scene, and keyed as one unit the
    // combinations never stopped being new.
    struct Job
    {
        const Program *program;
        uint32_t startPC;
        std::vector<uint32_t> roots;
        uint32_t regionEnd = 0; // a region [startPC, regionEnd) (see VU1Recompiler::setRegion)
        const std::set<uint32_t> *entries = nullptr; // likely entries from every upload of the unit
        uint32_t delayEnd = 0;  // regionEnd, or + 8 for a delay slot past it
        std::vector<uint32_t> cuts; // edges of other uploads inside the region
    };
    std::vector<Job> jobs;

    // From the ELF: each upload of the layout at its VU address, compiled as a
    // region (below).
    std::vector<std::unique_ptr<Program>> fromElf;
    if (!elfPath.empty())
    {
        std::ifstream elfIn(elfPath, std::ios::binary);
        const std::string elf((std::istreambuf_iterator<char>(elfIn)), std::istreambuf_iterator<char>());
        std::ifstream layoutIn(layoutPath);
        if (elf.empty() || !layoutIn)
        {
            std::fprintf(stderr, "cannot read %s or %s\n", elfPath.c_str(), layoutPath.c_str());
            return 1;
        }
        struct Upload
        {
            unsigned unit;
            unsigned long offset;
            unsigned address, length;
            std::string line;
        };
        std::vector<Upload> table;
        std::map<unsigned, std::set<unsigned>> boundaries; // per unit: every upload's start and end
        std::string line;
        while (std::getline(layoutIn, line))
        {
            // vu<unit> elf=0x<offset> vu=0x<address> len=<bytes>
            Upload u{0, 0, 0, 0, line};
            if (line.empty() || line[0] == '#' ||
                std::sscanf(line.c_str(), "vu%u elf=0x%lx vu=0x%x len=%u", &u.unit, &u.offset, &u.address, &u.length) != 4)
                continue;
            table.push_back(u);
            boundaries[u.unit].insert(u.address);
            boundaries[u.unit].insert(u.address + u.length);
        }
        // Likely entry points from every upload, per unit (see regionEntries).
        static std::map<unsigned, std::set<uint32_t>> s_unitEntries;
        for (const Upload &u : table)
        {
            std::set<uint32_t> &entries = s_unitEntries[u.unit];
            const uint32_t size = u.unit == 0 ? PS2_VU0_CODE_SIZE : PS2_VU1_CODE_SIZE;
            entries.insert(u.address);
            for (uint32_t i = 0; i + 8u <= u.length; i += 8u)
            {
                uint32_t lower = 0, upper = 0;
                std::memcpy(&lower, elf.data() + u.offset + i, 4);
                std::memcpy(&upper, elf.data() + u.offset + i + 4, 4);
                const uint32_t pc = u.address + i;
                const uint32_t op = (upper & 0x80000000u) ? 0xFFu : (lower >> 25) & 0x7Fu;
                const bool branch = op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u || op == 0x28u ||
                                    op == 0x29u || (op >= 0x2Cu && op <= 0x2Fu);
                // After a program end, an unconditional jump, or a call (its return),
                // and static branch targets: a jump table points at those as well.
                if ((upper & 0x40000000u) || op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u)
                    entries.insert((pc + 16u) & (size - 1u));
                if (branch && op != 0x24u && op != 0x25u)
                {
                    const int32_t imm = static_cast<int32_t>(lower << 21) >> 21;
                    entries.insert((pc + 8u + static_cast<uint32_t>(imm * 8)) & (size - 1u));
                }
            }
        }
        // Where the EE's code starts VU0 programs: VCALLMS holds the address, which
        // may be in the middle of an upload.
        for (size_t i = 0; i + 4u <= elf.size(); i += 4u)
        {
            uint32_t word = 0;
            std::memcpy(&word, elf.data() + i, 4);
            if ((word & 0xFFE0003Fu) == 0x4A000038u)
                s_unitEntries[0].insert(((word >> 6) & 0x7FFFu) * 8u & (PS2_VU0_CODE_SIZE - 1u));
        }
        // One upload command carries at most 256 pairs, so a big program arrives as
        // several pieces that follow each other both in the ELF and in VU memory.
        // They are one program: merged, branches between the pieces stay compiled.
        {
            std::sort(table.begin(), table.end(), [](const Upload &a, const Upload &b)
                      { return a.unit != b.unit ? a.unit < b.unit : a.offset < b.offset; });
            std::vector<Upload> merged;
            for (const Upload &u : table)
            {
                // Any group this piece continues (another upload can sort between two
                // pieces of the same program).
                auto group = std::find_if(merged.begin(), merged.end(), [&](const Upload &m)
                                          { return m.unit == u.unit && m.offset + m.length == u.offset &&
                                                   m.address + m.length == u.address; });
                if (group != merged.end())
                {
                    group->length += u.length;
                    continue;
                }
                merged.push_back(u);
            }
            table.swap(merged);
        }
        size_t uploads = 0, starts = 0;
        for (const Upload &u : table)
        {
            const unsigned unit = u.unit, length = u.length, address = u.address;
            const unsigned long offset = u.offset;
            line = u.line;
            const uint32_t codeSize = unit == 0 ? PS2_VU0_CODE_SIZE : PS2_VU1_CODE_SIZE;
            if (offset + length > elf.size() || address + length > codeSize || (address & 7u) || (length & 7u))
            {
                std::fprintf(stderr, "layout line out of range: %s\n", line.c_str());
                continue;
            }
            auto program = std::make_unique<Program>();
            program->codeSize = codeSize;
            program->code.assign(codeSize, 0u);
            std::memcpy(program->code.data() + address, elf.data() + offset, length);
            ++uploads;
            // And the whole upload as a region, entered at the likely jump targets
            // (jump tables the game fills in at run time land there). Each entry is
            // keyed by the code it reaches inside the upload, so an upload that
            // overwrites part of this one leaves the other entries usable. A branch
            // or program end in the last pair runs its delay slot from the pair
            // after the upload: one region per upload that can sit there.
            {
                const unsigned end = address + length;
                std::set<uint32_t> cutSet;
                for (const Upload &other : table)
                    if (other.unit == unit && !(other.address == address && other.length == length))
                        for (uint32_t edge : {other.address, other.address + other.length})
                            if (edge > address && edge < end)
                                cutSet.insert(edge);
                const std::vector<uint32_t> cuts(cutSet.begin(), cutSet.end());
                uint32_t lower = 0, upper = 0;
                std::memcpy(&lower, program->code.data() + end - 8u, 4);
                std::memcpy(&upper, program->code.data() + end - 4u, 4);
                const uint32_t op = (upper & 0x80000000u) ? 0xFFu : (lower >> 25) & 0x7Fu;
                const bool branch = op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u || op == 0x28u ||
                                    op == 0x29u || (op >= 0x2Cu && op <= 0x2Fu);
                bool any = false;
                if ((branch || (upper & 0x40000000u)) && end + 8u <= codeSize)
                    for (const Upload &other : table)
                        if (other.unit == unit && other.address <= end && end + 8u <= other.address + other.length)
                        {
                            auto variant = std::make_unique<Program>(*program);
                            std::memcpy(variant->code.data() + end, elf.data() + other.offset + (end - other.address), 8);
                            jobs.push_back({variant.get(), address, {}, end, &s_unitEntries[unit], end + 8u, cuts});
                            fromElf.push_back(std::move(variant));
                            any = true;
                        }
                if (!any)
                    jobs.push_back({program.get(), address, {}, end, &s_unitEntries[unit], end, cuts});
            }
            fromElf.push_back(std::move(program));
        }
        std::fprintf(stderr, "%s: %zu uploads\n", layoutPath.c_str(), uploads);
        (void)starts;
    }
    for (const auto &[ids, program] : programs)
    {
        std::vector<uint32_t> roots(program.jumps.begin(), program.jumps.end());
        jobs.push_back({&program, program.startPC, roots});
        if (!roots.empty())
            jobs.push_back({&program, program.startPC, {}});
        for (uint32_t target : roots)
            if (target != program.startPC)
                jobs.push_back({&program, target, {}});
    }
    for (const Job &job : jobs)
    {
        const Program &program = *job.program;
        uint64_t baseKey = ps2Vu1ProgramKey(program.code.data(), program.codeSize, job.startPC);
        std::vector<uint32_t> roots = job.roots;
        uint64_t fullKey = ps2Vu1ProgramKey(program.code.data(), program.codeSize, job.startPC, roots.data(),
                                            static_cast<uint32_t>(roots.size()));
        if (job.regionEnd != 0u)
        {
            // A region's name: its place and its bytes (entries are keyed separately).
            uint64_t hash = 1469598103934665603ull;
            auto mix = [&](uint32_t v) { for (int i = 0; i < 4; ++i) { hash ^= (v >> (8 * i)) & 0xFFu; hash *= 1099511628211ull; } };
            mix(program.codeSize);
            mix(job.startPC);
            mix(job.regionEnd);
            mix(job.delayEnd);
            for (uint32_t pc = job.startPC; pc < job.delayEnd; pc += 4u)
            {
                uint32_t w = 0;
                std::memcpy(&w, program.code.data() + pc, 4);
                mix(w);
            }
            baseKey = fullKey = hash;
        }
        if (std::getenv("VU1_RECOMP_VERBOSE"))
        {
            std::fprintf(stderr, "group base=%016llx pc=0x%x full=%016llx roots:", static_cast<unsigned long long>(baseKey),
                         job.startPC, static_cast<unsigned long long>(fullKey));
            for (uint32_t root : roots)
                std::fprintf(stderr, " %x", root);
            std::fprintf(stderr, "\n");
        }
        if (generated.count(fullKey))
            continue;
        VU1Recompiler recompiler(program.code.data(), job.startPC, roots, program.codeSize);
        if (job.regionEnd != 0u)
            recompiler.setRegion(job.startPC, job.regionEnd, job.delayEnd, job.entries, job.cuts);
        std::string text, reason;
        if (!recompiler.generate(fullKey, text, reason))
        {
            std::fprintf(stderr, "skipped %016llx (pc 0x%x): %s\n", static_cast<unsigned long long>(fullKey), job.startPC,
                         reason.c_str());
            ++skipped;
            continue;
        }
        Variant variant{baseKey, std::move(roots), std::move(text), recompiler.m_flagless};
        if (job.regionEnd != 0u)
        {
            variant.regionStart = job.startPC;
            variant.regionEnd = job.regionEnd;
            variant.codeSize = program.codeSize;
            variant.delayEnd = job.delayEnd;
            variant.cuts = job.cuts;
            for (uint32_t pc : recompiler.compiledEntries())
            {
                variant.entries.push_back(pc);
                variant.entryKeys.push_back(ps2Vu1RegionEntryKey(program.code.data(), program.codeSize, pc, job.startPC,
                                                                 job.regionEnd, job.delayEnd, job.cuts.data(),
                                                                 static_cast<uint32_t>(job.cuts.size())));
            }
        }
        generated.emplace(fullKey, std::move(variant));
    }
    std::fprintf(stderr, "%zu program variants compiled, %zu skipped\n", generated.size(), skipped);

    // <outDir>/vu1p_<key>.cpp per program (compiled in parallel) plus the
    // registry; files whose content is unchanged are left alone.
    const std::string dir = argv[1];
    {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec); // a fresh output folder is fine
    }
    auto writeIfChanged = [](const std::string &path, const std::string &content)
    {
        if (FILE *in = std::fopen(path.c_str(), "rb"))
        {
            std::string existing;
            char buffer[65536];
            size_t n;
            while ((n = std::fread(buffer, 1, sizeof(buffer), in)) > 0)
                existing.append(buffer, n);
            std::fclose(in);
            if (existing == content)
                return true;
        }
        FILE *out = std::fopen(path.c_str(), "wb");
        if (!out)
            return false;
        std::fwrite(content.data(), 1, content.size(), out);
        std::fclose(out);
        return true;
    };
    const char *prologue = "// Generated by tools/vu1_recomp.cpp; do not edit.\n"
                           "#include \"ps2_vu1_jit.h\"\n\n"
                           "#include <cmath>\n#include <cstring>\n\n"
                           "#pragma GCC diagnostic ignored \"-Wunused-label\"\n\n"
                           "PS2X_VU1_BEGIN\n\n"; // see ps2_vu1_jit.h (the AVX copy)
    const char *epilogue = "\nPS2X_VU1_END\n";
    std::string registry = prologue;
    for (const auto &[key, variant] : generated)
    {
        char name[64];
        std::snprintf(name, sizeof(name), "%llx", static_cast<unsigned long long>(key));
        std::string text = prologue;
        std::string function = variant.text;
        function.replace(0, std::strlen("static int"), "int");
        text += function;
        text += "extern const uint32_t vu1r_" + std::string(name) + "[] = {";
        for (uint32_t root : variant.roots)
            text += std::to_string(root) + "u, ";
        text += "0u};\n";
        text += epilogue;
        if (!writeIfChanged(dir + "/vu1p_" + name + ".cpp", text))
            return 1;
        registry += "int vu1p_" + std::string(name) + "(VU1Interpreter &, uint64_t);\nextern const uint32_t vu1r_" +
                    std::string(name) + "[];\n";
    }
    registry += "\nextern const VU1CompiledProgram g_ps2Vu1CompiledPrograms[] = {\n";
    size_t programCount = 0, regionCount = 0;
    for (const auto &[key, variant] : generated)
    {
        if (variant.regionEnd != 0u)
            continue;
        ++programCount;
        char line[256];
        std::snprintf(line, sizeof(line), "    {0x%016llxull, vu1p_%llx, vu1r_%llx, %zuu, 0x%016llxull, %s},\n",
                      static_cast<unsigned long long>(variant.baseKey), static_cast<unsigned long long>(key),
                      static_cast<unsigned long long>(key), variant.roots.size(), static_cast<unsigned long long>(key),
                      variant.flagless ? "true" : "false");
        registry += line;
    }
    registry += "    {0, nullptr, nullptr, 0u, 0, false},\n"; // never empty
    registry += "};\nextern const size_t g_ps2Vu1CompiledProgramCount = " + std::to_string(programCount) + ";\n";
    for (const auto &[key, variant] : generated)
    {
        if (variant.regionEnd == 0u)
            continue;
        char name[64];
        std::snprintf(name, sizeof(name), "%llx", static_cast<unsigned long long>(key));
        registry += "static const uint32_t vu1e_" + std::string(name) + "[] = {";
        for (uint32_t pc : variant.entries)
            registry += std::to_string(pc) + "u, ";
        registry += "0u};\nstatic const uint64_t vu1k_" + std::string(name) + "[] = {";
        for (uint64_t k : variant.entryKeys)
        {
            char hex[32];
            std::snprintf(hex, sizeof(hex), "0x%016llxull, ", static_cast<unsigned long long>(k));
            registry += hex;
        }
        registry += "0ull};\nstatic const uint32_t vu1c_" + std::string(name) + "[] = {";
        for (uint32_t cut : variant.cuts)
            registry += std::to_string(cut) + "u, ";
        registry += "0u};\n";
    }
    registry += "\nextern const VU1CompiledRegion g_ps2Vu1CompiledRegions[] = {\n";
    for (const auto &[key, variant] : generated)
    {
        if (variant.regionEnd == 0u)
            continue;
        ++regionCount;
        char line[256];
        std::snprintf(line, sizeof(line),
                      "    {0x%016llxull, vu1p_%llx, %uu, %uu, %uu, vu1e_%llx, vu1k_%llx, %zuu, %uu, vu1c_%llx, %zuu},\n",
                      static_cast<unsigned long long>(key), static_cast<unsigned long long>(key), variant.codeSize,
                      variant.regionStart, variant.regionEnd, static_cast<unsigned long long>(key),
                      static_cast<unsigned long long>(key), variant.entries.size(), variant.delayEnd,
                      static_cast<unsigned long long>(key), variant.cuts.size());
        registry += line;
    }
    registry += "    {0, nullptr, 0u, 0u, 0u, nullptr, nullptr, 0u, 0u, nullptr, 0u},\n";
    registry += "};\nextern const size_t g_ps2Vu1CompiledRegionCount = " + std::to_string(regionCount) + ";\n";
    registry += epilogue;
    if (!writeIfChanged(dir + "/vu1_programs.cpp", registry))
        return 1;
    // Remove programs from earlier runs that are no longer generated.
    std::set<std::string> current;
    for (const auto &[key, variant] : generated)
    {
        char name[64];
        std::snprintf(name, sizeof(name), "vu1p_%llx.cpp", static_cast<unsigned long long>(key));
        current.insert(name);
    }
    for (const auto &entry : std::filesystem::directory_iterator(dir))
    {
        const std::string file = entry.path().filename().string();
        if (file.rfind("vu1p_", 0) == 0 && file.size() > 4 && file.substr(file.size() - 4) == ".cpp" && !current.count(file))
            std::filesystem::remove(entry.path());
    }
    return 0;
}
