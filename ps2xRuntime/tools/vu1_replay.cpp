// Offline VU1 replay benchmark. Replays MSCALs captured with
// PS2X_VU1_CAPTURE=<file>,<startFrame>,<count> and checks that the final VU1
// state, VU1 data memory and XGKICK output match the capture bit for bit.
//
// usage: vu1_replay <capture.bin> [passes]
#define private public // markVU1CodeModified() is a private PS2Memory helper
#include "runtime/ps2_memory.h"
#undef private
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_vu1.h"
#include "ps2_runtime.h"

#include <csignal>
#include <sys/time.h>
#include <ucontext.h>
#include <chrono>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// Microseconds of VU run time since `before` (a ps2VuRunTotals(unit).micros).
// The tick rate is re-estimated on every read, so two reads with no run in
// between can differ by a rounding step either way: never below zero.
static uint64_t microsSince(int unit, uint64_t before)
{
    const uint64_t now = ps2VuRunTotals(unit).micros;
    return now > before ? now - before : 0u;
}


// The runtime library references the generated function table; the replay
// tool runs no guest code.
const uint32_t g_ps2RecompiledFunctionTableBase = 0;
const uint32_t g_ps2RecompiledFunctionTableEnd = 0;
const uint32_t g_ps2RecompiledFunctionTableSlotCount = 0;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[1] = {};

extern std::atomic<uint64_t> g_ps2Vu1ExitEnded; // ps2_vu1_core.cpp

namespace
{
    // VU1_PROFILE=<file>: SIGPROF samples of the host RIP, written as
    // "offset-from-profileHandler" u32s (map with tools/rip_hist.py).
    std::vector<uint32_t> g_samples;
    void profileHandler(int, siginfo_t *, void *contextPtr)
    {
        const auto *context = static_cast<const ucontext_t *>(contextPtr);
        if (g_samples.size() < g_samples.capacity())
            g_samples.push_back(static_cast<uint32_t>(context->uc_mcontext.gregs[REG_RIP] -
                                                      reinterpret_cast<uint64_t>(&profileHandler)));
    }

    struct Record
    {
        uint32_t startPC = 0, top = 0, itop = 0;
        bool vu0 = false; // 'CVU0' record: 4 KB code/data and the VU0 unit
        uint32_t codeSize = PS2_VU1_CODE_SIZE;
        uint32_t dataSize = PS2_VU1_DATA_SIZE;
        VU1State before{};
        std::vector<uint8_t> code, dataBefore, dataAfter;
        VU1State after{};
    };

    // flagless: a compiled program that maintains no MAC/status flags ran.
    bool sameState(const VU1State &a, const VU1State &b, bool flagless)
    {
        return std::memcmp(a.vf, b.vf, sizeof(a.vf)) == 0 && std::memcmp(a.vi, b.vi, sizeof(a.vi)) == 0 &&
               std::memcmp(a.acc, b.acc, sizeof(a.acc)) == 0 && std::memcmp(&a.q, &b.q, 4) == 0 &&
               std::memcmp(&a.p, &b.p, 4) == 0 && std::memcmp(&a.i, &b.i, 4) == 0 && a.r == b.r &&
               (flagless || (a.mac == b.mac && a.status == b.status)) && a.clip == b.clip && a.pc == b.pc;
    }
    void printDifferences(const VU1State &now, const VU1State &want)
    {
        const auto differs = [](const char *what, uint32_t reg, uint32_t c, const void *a, const void *b)
        {
            uint32_t have, expected;
            std::memcpy(&have, a, 4);
            std::memcpy(&expected, b, 4);
            if (have != expected)
                std::printf(" %s%u.%c %08x (want %08x)", what, reg, "xyzw"[c], have, expected);
        };
        for (uint32_t reg = 0; reg < 32u; ++reg)
            for (uint32_t c = 0; c < 4u; ++c)
                differs("vf", reg, c, &now.vf[reg][c], &want.vf[reg][c]);
        for (uint32_t c = 0; c < 4u; ++c)
            differs("acc", 0u, c, &now.acc[c], &want.acc[c]);
        for (uint32_t reg = 0; reg < 16u; ++reg)
            differs("vi", reg, 0u, &now.vi[reg], &want.vi[reg]);
        differs("q", 0u, 0u, &now.q, &want.q);
        differs("p", 0u, 0u, &now.p, &want.p);
        differs("i", 0u, 0u, &now.i, &want.i);
        differs("clip", 0u, 0u, &now.clip, &want.clip);
        differs("mac", 0u, 0u, &now.mac, &want.mac);
        differs("status", 0u, 0u, &now.status, &want.status);
        differs("pc", 0u, 0u, &now.pc, &want.pc);
    }
}

int main(int argc, char **argv)
{
    g_ps2VuCountEvery = 1u;
    g_ps2VuRunTiming = true; // the per-record and total VU times below
    if (argc < 2)
    {
        std::fprintf(stderr, "usage: %s <capture.bin> [passes]\n", argv[0]);
        return 2;
    }
    const int passes = argc > 2 ? std::atoi(argv[2]) : 1;

    std::vector<Record> records;
    if (FILE *f = std::fopen(argv[1], "rb"))
    {
        for (;;)
        {
            uint32_t header[4];
            if (std::fread(header, sizeof(header), 1, f) != 1)
                break;
            Record r;
            if (header[0] == 0x30555643u) // 'CVU0'
            {
                r.vu0 = true;
                r.codeSize = PS2_VU0_CODE_SIZE;
                r.dataSize = PS2_VU0_DATA_SIZE;
            }
            else if (header[0] == 0x31555643u) // 'CVU1'
            {
                r.vu0 = false;
                r.codeSize = PS2_VU1_CODE_SIZE;
                r.dataSize = PS2_VU1_DATA_SIZE;
            }
            else
            {
                std::fprintf(stderr, "bad record magic\n");
                return 1;
            }
            r.startPC = header[1];
            r.top = header[2];
            r.itop = header[3];
            r.code.resize(r.codeSize);
            r.dataBefore.resize(r.dataSize);
            r.dataAfter.resize(r.dataSize);
            if (std::fread(&r.before, sizeof(VU1State), 1, f) != 1 ||
                std::fread(r.code.data(), 1, r.code.size(), f) != r.code.size() ||
                std::fread(r.dataBefore.data(), 1, r.dataBefore.size(), f) != r.dataBefore.size() ||
                std::fread(&r.after, sizeof(VU1State), 1, f) != 1 ||
                std::fread(r.dataAfter.data(), 1, r.dataAfter.size(), f) != r.dataAfter.size())
                break; // truncated tail
            records.push_back(std::move(r));
        }
        std::fclose(f);
    }
    std::printf("%zu records\n", records.size());

    PS2Memory memory;
    if (!memory.initialize())
        return 1;
    GS gs;
    uint64_t gifHash = 1469598103934665603ull;
    uint64_t gifBytes = 0;
    memory.setGifPacketCallback([&](const uint8_t *data, uint32_t size)
                                {
                                    gifBytes += size;
                                    for (uint32_t i = 0; i < size; ++i)
                                        gifHash = (gifHash ^ data[i]) * 1099511628211ull; });
    VU1Interpreter vu1(VU1Interpreter::Unit::VU1);
    VU1Interpreter vu0(VU1Interpreter::Unit::VU0);

    const char *profilePath = std::getenv("VU1_PROFILE");
    if (profilePath)
    {
        g_samples.reserve(1u << 22);
        struct sigaction action{};
        action.sa_sigaction = profileHandler;
        action.sa_flags = SA_SIGINFO | SA_RESTART;
        sigaction(SIGPROF, &action, nullptr);
        itimerval timer{{0, 100}, {0, 100}};
        setitimer(ITIMER_PROF, &timer, nullptr);
    }

    // PS2X_VU1_FOOTPRINT=1: report which bytes of VU1 data memory each program
    // writes, by diffing the captured before/after images. Two programs can only be
    // run on different threads if their writes do not overlap - and if the dominant
    // pair turns out to be double-buffered (each writing its own half), that is the
    // evidence for doing it.
    if (std::getenv("PS2X_VU1_FOOTPRINT") != nullptr)
    {
        struct Range
        {
            uint32_t lo = 0xFFFFFFFFu, hi = 0u, touches = 0u, records = 0u;
        };
        std::map<uint32_t, Range> byProgram;
        for (const Record &r : records)
        {
            if (r.vu0 || r.dataBefore.size() != r.dataAfter.size())
                continue;
            Range &range = byProgram[r.startPC];
            ++range.records;
            for (size_t b = 0; b < r.dataBefore.size(); ++b)
            {
                if (r.dataBefore[b] == r.dataAfter[b])
                    continue;
                ++range.touches;
                range.lo = std::min<uint32_t>(range.lo, static_cast<uint32_t>(b & ~0x0Fu));
                range.hi = std::max<uint32_t>(range.hi, static_cast<uint32_t>(b | 0x0Fu));
            }
        }
        std::printf("\nVU1 data memory written, per program (bytes, 16-aligned):\n");
        std::printf("   %-10s %8s %10s %14s %14s\n", "pc", "records", "changed", "writes from", "writes to");
        std::vector<std::pair<uint32_t, Range>> ranked(byProgram.begin(), byProgram.end());
        std::sort(ranked.begin(), ranked.end(),
                  [](const auto &a, const auto &b) { return a.second.touches > b.second.touches; });
        for (const auto &entry : ranked)
            if (entry.second.touches != 0u)
                std::printf("   0x%-8x %8u %10u      0x%06x      0x%06x\n", entry.first, entry.second.records,
                            entry.second.touches, entry.second.lo, entry.second.hi);
        // What decides whether two programs can run on different threads is not
        // whether their writes overlap over a whole capture, but whether the ones
        // that run next to each other do. A double-buffered pair shows up here as
        // adjacent records touching disjoint bytes.
        std::vector<std::vector<uint8_t>> written;
        written.reserve(records.size());
        for (const Record &r : records)
        {
            std::vector<uint8_t> touched(r.vu0 ? 0u : r.dataBefore.size(), 0u);
            if (!r.vu0 && r.dataBefore.size() == r.dataAfter.size())
                for (size_t b = 0; b < touched.size(); ++b)
                    touched[b] = r.dataBefore[b] != r.dataAfter[b] ? 1u : 0u;
            written.push_back(std::move(touched));
        }
        size_t pairs = 0, disjoint = 0, overlapPairs = 0;
        size_t overlapBytesTotal = 0, overlapWorst = 0;
        for (size_t i = 0; i + 1 < written.size(); ++i)
        {
            if (written[i].empty() || written[i + 1].empty())
                continue;
            ++pairs;
            size_t overlap = 0;
            const size_t n = std::min(written[i].size(), written[i + 1].size());
            for (size_t b = 0; b < n; ++b)
                overlap += (written[i][b] & written[i + 1][b]);
            if (overlap == 0u)
                ++disjoint;
            else
            {
                ++overlapPairs;
                overlapBytesTotal += overlap;
                overlapWorst = std::max(overlapWorst, overlap);
            }
        }
        std::printf("\nadjacent pairs: %zu checked, %zu disjoint (%.1f%%), %zu overlapping, median overlap %zu bytes, worst %zu\n",
                    pairs, disjoint, pairs ? 100.0 * static_cast<double>(disjoint) / static_cast<double>(pairs) : 0.0,
                    overlapPairs, overlapPairs ? overlapBytesTotal / overlapPairs : 0u, overlapWorst);
        // Where the overlaps actually are. A handful of fixed words is a handshake
        // that a parallel runner can order or own; a wide scatter is a shared buffer
        // and means these two programs genuinely interact.
        std::map<uint32_t, size_t> hotBytes;
        for (size_t i = 0; i + 1 < written.size(); ++i)
        {
            if (written[i].empty() || written[i + 1].empty())
                continue;
            const size_t n = std::min(written[i].size(), written[i + 1].size());
            for (size_t b = 0; b < n; ++b)
                if (written[i][b] & written[i + 1][b])
                    ++hotBytes[static_cast<uint32_t>(b & ~0x0Fu)];
        }
        std::vector<std::pair<size_t, uint32_t>> hot(hotBytes.begin(), hotBytes.end());
        std::sort(hot.begin(), hot.end(), std::greater<>());
        std::printf("\nwhere the overlaps are (16-byte blocks, most frequent first):\n");
        for (size_t i = 0; i < hot.size() && i < 12u; ++i)
            std::printf("    0x%06x  overlaps in %zu of the %zu overlapping pairs\n", hot[i].second, hot[i].first,
                        overlapPairs);
        const Range *a = ranked.size() > 0 ? &ranked[0].second : nullptr;
        const Range *b = ranked.size() > 1 ? &ranked[1].second : nullptr;
        if (a != nullptr && b != nullptr)
            std::printf("\nthe two busiest programs %s\n",
                        (a->hi < b->lo || b->hi < a->lo) ? "write disjoint ranges - plausible to run in parallel"
                                                        : "OVERLAP - not independent as they stand");
        return 0;
    }

    // PS2X_VU1_SCHEDULE=1: simulate an in-order, out-of-order-completion parallel
    // runner over the captured workload, using each record's real write set and its
    // real VU1 duration, and report the speedup against running them serially.
    //
    // This is an upper bound and worth knowing it: it enforces write-after-write only.
    // A consumer that *reads* what an earlier program wrote is invisible to it, and
    // that handshake is exactly what a double-buffered VU1 stream is full of, so the
    // real design will do worse. If the bound is not comfortably above the ~1.45x
    // this machine needs, there is no point building it.
    if (std::getenv("PS2X_VU1_SCHEDULE") != nullptr)
    {
        struct Job
        {
            std::vector<uint8_t> writes;
            double seconds = 0.0;
        };
        std::vector<Job> jobs(records.size());
        for (size_t i = 0; i < records.size(); ++i)
        {
            const Record &r = records[i];
            Job &job = jobs[i];
            job.writes.assign(r.vu0 ? 0u : r.dataBefore.size(), 0u);
            if (!r.vu0 && r.dataBefore.size() == r.dataAfter.size())
                for (size_t b = 0; b < job.writes.size(); ++b)
                    job.writes[b] = r.dataBefore[b] != r.dataAfter[b] ? 1u : 0u;
            uint8_t *const code = r.vu0 ? memory.getVU0Code() : memory.getVU1Code();
            uint8_t *const data = r.vu0 ? memory.getVU0Data() : memory.getVU1Data();
            if (std::memcmp(code, r.code.data(), r.codeSize) != 0)
            {
                std::memcpy(code, r.code.data(), r.codeSize);
                if (r.vu0)
                    memory.markVU0CodeModified();
                else
                    memory.markVU1CodeModified();
            }
            std::memcpy(data, r.dataBefore.data(), r.dataSize);
            VU1Interpreter &vu = r.vu0 ? vu0 : vu1;
            vu.state() = r.before;
            vu.clearRanFlagless();
            const uint64_t before = ps2VuRunTotals(r.vu0 ? 0 : 1).micros;
            vu.execute(code, r.codeSize, data, r.dataSize, gs, &memory, r.startPC, r.top, r.itop, 65536);
            job.seconds = static_cast<double>(microsSince(r.vu0 ? 0 : 1, before)) / 1e6;
        }
        double serial = 0.0;
        for (const Job &job : jobs)
            serial += job.seconds;
        const auto conflict = [&](size_t a, size_t b)
        {
            const size_t n = std::min(jobs[a].writes.size(), jobs[b].writes.size());
            for (size_t i = 0; i < n; ++i)
                if (jobs[a].writes[i] & jobs[b].writes[i])
                    return true;
            return false;
        };
        std::printf("\nparallel schedule over %zu records, serial VU1 time %.4f s\n", jobs.size(), serial);
        for (const int workers : {2, 3, 4, 6})
        {
            std::vector<char> started(jobs.size(), 0);
            std::vector<double> remaining(jobs.size(), 0.0);
            std::vector<size_t> running;
            double now = 0.0;
            for (;;)
            {
                bool progress = true;
                while (progress && static_cast<int>(running.size()) < workers)
                {
                    progress = false;
                    for (size_t i = 0; i < jobs.size(); ++i)
                    {
                        if (started[i] != 0)
                            continue;
                        bool blocked = false;
                        for (const size_t j : running)
                            if (conflict(j, i))
                                blocked = true;
                        if (blocked)
                            break; // in order: this one must go first
                        started[i] = 1;
                        remaining[i] = jobs[i].seconds;
                        running.push_back(i);
                        progress = true;
                        break;
                    }
                }
                if (running.empty())
                    break;
                double step = 1e300;
                for (const size_t j : running)
                    step = std::min(step, remaining[j]);
                now += step;
                for (size_t k = 0; k < running.size();)
                {
                    remaining[running[k]] -= step;
                    if (remaining[running[k]] <= 1e-12)
                        running.erase(running.begin() + static_cast<std::ptrdiff_t>(k));
                    else
                        ++k;
                }
            }
            std::printf("    %d workers: %.4f s  ->  %.2fx (bound, write-after-write only)\n", workers, now,
                        now > 0.0 ? serial / now : 0.0);
        }
        return 0;
    }

    // VU1_REPLAY_FUZZ=<seed>: each recorded program, or its code from another entry
    // point, over memory and registers with random changes: compiled against
    // interpreted. Reaches the code and the numbers the recordings do not have.
    if (const char *fuzz = std::getenv("VU1_REPLAY_FUZZ"))
    {
        uint64_t random = static_cast<uint64_t>(std::atoll(fuzz)) * 0x9E3779B97F4A7C15ull + 1u;
        const auto next = [&random]()
        {
            random ^= random << 13;
            random ^= random >> 7;
            random ^= random << 17;
            return static_cast<uint32_t>(random >> 16);
        };
        const uint32_t special = std::getenv("VU1_REPLAY_FUZZ_SPECIAL") ? static_cast<uint32_t>(std::atoi(std::getenv("VU1_REPLAY_FUZZ_SPECIAL"))) : 0u; // percent
        const auto word = [&](uint32_t old) -> uint32_t
        {
            static const uint32_t s_special[] = {0u,          0x80000000u, 1u,          0x807FFFFFu, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x7F800000u,
                                                 0xFF800000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 0x7E123456u, 0xFE654321u, 0x00800000u, 0x81000001u};
            if (next() % 100u < special)
                return next() % 4u == 0u ? next() ^ next() << 16 : s_special[next() % std::size(s_special)];
            switch (next() % 4u)
            {
            case 0: return (0x38000000u + next() % 0x10000000u) | (next() & 1u) << 31; // +-3e-5 .. 1.3e5
            case 1: return next() % 1024u;
            case 2: return old ^ (next() & 0x80000FFFu);
            default: return old;
            }
        };
        // VU1_REPLAY_FUZZ_LOG=<file>: a line for every compiled run, to compare builds.
        FILE *const log = std::getenv("VU1_REPLAY_FUZZ_LOG") ? std::fopen(std::getenv("VU1_REPLAY_FUZZ_LOG"), "w") : nullptr;
        size_t runs = 0, compared = 0, aborted = 0, bad = 0;
        std::map<uint32_t, uint32_t> badAt;
        for (int pass = 0; pass < passes; ++pass)
            for (size_t index = 0; index < records.size(); ++index)
            {
                const Record &r = records[index];
                if (r.vu0)
                    continue;
                uint8_t *const code = memory.getVU1Code(), *const data = memory.getVU1Data();
                if (std::memcmp(code, r.code.data(), r.codeSize) != 0)
                {
                    std::memcpy(code, r.code.data(), r.codeSize);
                    memory.markVU1CodeModified();
                }
                const uint32_t pc = next() % 3u == 0u ? r.startPC : (next() % (r.codeSize / 8u)) * 8u;
                std::vector<uint8_t> input = r.dataBefore;
                VU1State state = r.before;
                const uint32_t changes = next() % 5u == 0u ? 256u : 1u << next() % 6u;
                const auto change = [&](void *at)
                {
                    uint32_t w;
                    std::memcpy(&w, at, 4);
                    w = word(w);
                    std::memcpy(at, &w, 4);
                };
                for (uint32_t k = 0; k < changes; ++k)
                    change(input.data() + next() % (input.size() / 4u) * 4u);
                for (uint32_t k = next() % 24u; k != 0u; --k)
                    change(&state.vf[1u + next() % 31u][next() % 4u]);
                for (uint32_t k = next() % 6u; k != 0u; --k)
                    state.vi[1u + next() % 15u] = static_cast<int16_t>(next() % 1024u);
                if (pc != r.startPC) // a return address and stack pointer, so that it gets somewhere
                    state.vi[14] = 0x300, state.vi[15] = static_cast<int32_t>(next() % (r.codeSize / 8u));
                struct Result
                {
                    VU1State state;
                    std::vector<uint8_t> data;
                    uint64_t gif, bytes, cycles;
                    bool aborted;
                } results[2];
                bool compiled = false, ended = true;
                for (int k = 0; k < 2 && (k == 0 || (compiled && ended)); ++k)
                {
                    static const VU1CompiledFn s_interpret = nullptr;
                    std::memcpy(data, input.data(), input.size());
                    vu1.reset();
                    vu1.state() = state;
                    vu1.clearRanFlagless();
                    gifHash = 1469598103934665603ull;
                    gifBytes = 0u;
                    const uint64_t compiledBefore = g_ps2Vu1CompiledCalls.load(), cyclesBefore = ps2VuRunTotals(1).cycles;
                    vu1.execute(code, r.codeSize, data, r.dataSize, gs, &memory, pc, r.top, r.itop, 20000, k == 0 ? nullptr : &s_interpret);
                    results[k] = {vu1.state(), std::vector<uint8_t>(data, data + r.dataSize), gifHash, gifBytes, ps2VuRunTotals(1).cycles - cyclesBefore, vu1.aborted()};
                    if (k == 0)
                        compiled = g_ps2Vu1CompiledCalls.load() != compiledBefore;
                    ended = ended && results[k].cycles < 19000u;
                }
                runs += compiled;
                if (log != nullptr && compiled)
                {
                    const Result &q = results[0];
                    uint64_t hash = 1469598103934665603ull;
                    const auto add = [&hash](const void *p, size_t size)
                    {
                        for (size_t k = 0; k < size; ++k)
                            hash = (hash ^ static_cast<const uint8_t *>(p)[k]) * 1099511628211ull;
                    };
                    add(q.state.vf, sizeof(q.state.vf));
                    add(q.state.vi, sizeof(q.state.vi));
                    add(q.state.acc, sizeof(q.state.acc));
                    add(&q.state.q, 4), add(&q.state.p, 4), add(&q.state.i, 4), add(&q.state.r, 4), add(&q.state.clip, 4);
                    add(q.data.data(), q.data.size());
                    std::fprintf(log, "%d %zu pc %x to %x cycles %llu%s packets %016llx rest %016llx\n", pass, index, pc, q.state.pc,
                                 static_cast<unsigned long long>(q.cycles), q.aborted ? " aborted" : ended ? "" : " cut", static_cast<unsigned long long>(q.gif),
                                 static_cast<unsigned long long>(hash));
                }
                if (!compiled || !ended)
                    continue;
                if (results[0].aborted && results[1].aborted)
                {
                    ++aborted;
                    continue;
                }
                ++compared;
                const bool flagless = true; // compiled programs without flag readers leave MAC/status alone
                if (sameState(results[0].state, results[1].state, flagless) && results[0].data == results[1].data && results[0].gif == results[1].gif &&
                    results[0].cycles == results[1].cycles)
                    continue;
                ++bad;
                ++badAt[pc];
                if (bad <= 12u)
                {
                    std::printf("differs: record %zu pc=0x%x cycles %llu/%llu:", index, pc, static_cast<unsigned long long>(results[0].cycles),
                                static_cast<unsigned long long>(results[1].cycles));
                    printDifferences(results[0].state, results[1].state);
                    for (size_t q = 0, shown = 0; q + 4u <= input.size() && shown < 4u; q += 4u)
                        if (std::memcmp(&results[0].data[q], &results[1].data[q], 4) != 0)
                        {
                            uint32_t have, want;
                            std::memcpy(&have, &results[0].data[q], 4);
                            std::memcpy(&want, &results[1].data[q], 4);
                            std::printf(" [%zx.%c] %08x (want %08x)", q / 16u, "xyzw"[q / 4u % 4u], have, want), ++shown;
                        }
                    std::printf("%s\n", results[0].gif != results[1].gif ? " packets" : "");
                }
            }
        if (log != nullptr)
            std::fclose(log);
        std::printf("fuzz: %zu compiled runs, %zu compared, %zu aborted, %zu differ\n", runs, compared, aborted, bad);
        for (const auto &[pc, count] : badAt)
            std::printf("   0x%x: %u\n", pc, count);
        return bad != 0u;
    }

    size_t mismatches = 0, sliced = 0;
    double seconds = 0.0;
    // Per-program VU1 time, so the cost can be read by *what* is being run rather
    // than as one average over a capture. The average hides the thing that decides
    // where to work: a program can be expensive because it is long, or because it is
    // expensive per cycle, and those are different problems.
    struct ProgramStat
    {
        uint64_t calls = 0;
        uint64_t cycles = 0;
        uint64_t micros = 0;
    };
    std::map<uint32_t, ProgramStat> byProgram;
    // Counters for the per-cycle comparison with the game's perf log.
    const uint64_t cyclesBefore = ps2VuRunTotals(1).cycles;
    const uint64_t microsBefore = ps2VuRunTotals(1).micros;
    const uint64_t callsBefore = ps2VuRunTotals(1).calls;
    for (int pass = 0; pass < passes; ++pass)
    {
        for (size_t index = 0; index < records.size(); ++index)
        {
            const Record &r = records[index];
            uint8_t *const code = r.vu0 ? memory.getVU0Code() : memory.getVU1Code();
            uint8_t *const data = r.vu0 ? memory.getVU0Data() : memory.getVU1Data();
            if (std::memcmp(code, r.code.data(), r.codeSize) != 0)
            {
                std::memcpy(code, r.code.data(), r.codeSize);
                if (r.vu0)
                    memory.markVU0CodeModified();
                else
                    memory.markVU1CodeModified();
            }
            std::memcpy(data, r.dataBefore.data(), r.dataSize);
            VU1Interpreter &vu = r.vu0 ? vu0 : vu1;
            vu.state() = r.before;
            vu.clearRanFlagless();

            const uint64_t recordCycles0 = ps2VuRunTotals(1).cycles;
            const uint64_t recordMicros0 = ps2VuRunTotals(1).micros;
            const auto t0 = std::chrono::steady_clock::now();
            // VU1_REPLAY_SLICE=<seed>: the compiled program is stopped by its cycle budget
            // at a random place and the interpreter finishes; the result must not change.
            static const char *const s_slice = std::getenv("VU1_REPLAY_SLICE");
            static uint32_t s_random = s_slice ? static_cast<uint32_t>(std::atoi(s_slice)) * 2654435761u | 1u : 0u;
            uint32_t budget = 65536u;
            if (s_slice)
            {
                s_random ^= s_random << 13;
                s_random ^= s_random >> 17;
                s_random ^= s_random << 5;
                budget = 1u + s_random % 1999u;
            }
            const uint64_t endedBefore = g_ps2Vu1ExitEnded.load();
            vu.execute(code, r.codeSize, data, r.dataSize, gs, &memory, r.startPC, r.top, r.itop, budget);
            if (s_slice && g_ps2Vu1ExitEnded.load() == endedBefore)
            {
                ++sliced;
                vu.resume(code, r.codeSize, data, r.dataSize, gs, &memory, r.top, r.itop, 65536);
            }
            seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (!r.vu0)
            {
                ProgramStat &stat = byProgram[r.startPC];
                ++stat.calls;
                stat.cycles += ps2VuRunTotals(1).cycles - recordCycles0;
                stat.micros += microsSince(1, recordMicros0);
            }

            if (pass == 0 && (!sameState(vu.state(), r.after, vu.ranFlaglessProgram()) ||
                              std::memcmp(data, r.dataAfter.data(), r.dataSize) != 0))
            {
                if (mismatches < 10)
                {
                    std::printf("mismatch: record %zu pc=0x%x:", index, r.startPC);
                    printDifferences(vu.state(), r.after);
                    std::printf("%s%s\n", std::memcmp(data, r.dataAfter.data(), r.dataSize) != 0 ? " memory" : "",
                                vu.ranFlaglessProgram() ? " (keeps no flags)" : "");
                }
                ++mismatches;
            }
        }
    }
    if (sliced != 0u)
        std::printf("stopped by the budget: %zu\n", sliced);
    std::printf("mismatches=%zu time=%.3fs (%.1f us/record) gifBytes=%llu gifHash=%016llx\n", mismatches, seconds,
                seconds * 1e6 / static_cast<double>(records.size() * passes), static_cast<unsigned long long>(gifBytes / passes),
                static_cast<unsigned long long>(gifHash));
    {
        // The VU's own cycle count over the same work, so this can be compared with
        // the game's perf log per *cycle* rather than per call: a call's length
        // varies by more than an order of magnitude between scenes, so per-call
        // figures taken from different scenes are not comparable.
        const uint64_t cycles = ps2VuRunTotals(1).cycles - cyclesBefore;
        const uint64_t vuCalls = ps2VuRunTotals(1).calls - callsBefore;
        if (cycles != 0u)
            std::printf("cycles=%llu vuCalls=%llu cyc/call=%.1f us/call=%.2f ns/cycle=%.3f\n",
                        static_cast<unsigned long long>(cycles), static_cast<unsigned long long>(vuCalls),
                        static_cast<double>(cycles) / static_cast<double>(vuCalls), seconds * 1e6 / static_cast<double>(vuCalls),
                        seconds * 1e9 / static_cast<double>(cycles));
    }
    {
        // VU1's own host time, which is *not* what `seconds` above measures.
        //
        // `execute()` returns only after the XGKICK output has been handed to a
        // real GS backend, so `seconds` is the cost of the VU1 work *and* the GS
        // work that consumes its output: a profile of this tool is dominated by
        // gsgpu::Renderer::* rather than by the generated VU1 programs. Timing the
        // VU1 emulation alone has to come from the runtime's own counter, and this
        // is the figure that lines up with the game's perf log, whose vu1Ms is the
        // same quantity measured inside the running game.
        const uint64_t micros = microsSince(1, microsBefore);
        const uint64_t vuCalls = ps2VuRunTotals(1).calls - callsBefore;
        if (vuCalls != 0u)
            std::printf("vu1Only: us/call=%.2f total=%.3fs  (execute()=%.1f us/record includes the GS)\n",
                        static_cast<double>(micros) / static_cast<double>(vuCalls), micros / 1e6, seconds * 1e6 / static_cast<double>(records.size() * passes));
    }
    {
        // Ranked by total VU1 time: which programs pay for the capture, and whether
        // they pay because they run a lot or because each cycle costs more.
        std::vector<std::pair<double, uint32_t>> ranked;
        for (const auto &entry : byProgram)
            ranked.emplace_back(static_cast<double>(entry.second.micros) / passes, entry.first);
        std::sort(ranked.begin(), ranked.end(), std::greater<>());
        std::printf("\nper program (VU1 only, top %zu of %zu):\n", std::min<size_t>(ranked.size(), 12u), ranked.size());
        std::printf("   %-10s %8s %9s %9s %9s %8s\n", "pc", "share", "calls", "cyc/call", "us/call", "ns/cyc");
        double total = 0.0;
        for (const auto &entry : ranked)
            total += entry.first;
        for (size_t i = 0; i < ranked.size() && i < 12u; ++i)
        {
            const ProgramStat &stat = byProgram[ranked[i].second];
            const uint64_t calls = stat.calls / static_cast<uint64_t>(passes);
            const uint64_t cycles = stat.cycles / static_cast<uint64_t>(passes);
            const double micros = static_cast<double>(stat.micros) / passes;
            std::printf("   0x%-8x %7.1f%% %9llu %9.1f %9.2f %8.2f\n", ranked[i].second,
                        total > 0.0 ? 100.0 * micros / total : 0.0, static_cast<unsigned long long>(calls),
                        calls != 0u ? static_cast<double>(cycles) / static_cast<double>(calls) : 0.0,
                        calls != 0u ? micros / static_cast<double>(calls) : 0.0,
                        cycles != 0u ? micros * 1000.0 / static_cast<double>(cycles) : 0.0);
        }
    }
    if (profilePath)
    {
        itimerval off{};
        setitimer(ITIMER_PROF, &off, nullptr);
        if (FILE *f = std::fopen(profilePath, "wb"))
        {
            std::fwrite(g_samples.data(), sizeof(uint32_t), g_samples.size(), f);
            std::fclose(f);
        }
        // <file>.maps for tools/prof_analyze.py (samples in shared libraries).
        if (FILE *f = std::fopen((std::string(profilePath) + ".maps").c_str(), "w"))
        {
            std::fprintf(f, "handler %llx\n", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&profileHandler)));
            if (FILE *maps = std::fopen("/proc/self/maps", "r"))
            {
                char line[512];
                while (std::fgets(line, sizeof(line), maps))
                    std::fputs(line, f);
                std::fclose(maps);
            }
            std::fclose(f);
        }
    }
    return mismatches == 0 ? 0 : 1;
}
