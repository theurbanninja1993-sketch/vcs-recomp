// Offline replay of whole VIF1 batches (PS2X_VIF1_CAPTURE, see ps2_memory.cpp).
// Runs each batch in one piece, then asks of every program entry whether a run
// of the stream may start there: with the VU registers scrambled and only what
// VIF itself wrote in VU1 memory, does it send the GS the same packets up to
// the next such start?
//
// usage: vif1_replay <capture.bin> [entries]
#define private public
#include "runtime/ps2_memory.h"
#undef private
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_vu1.h"
#include "../src/lib/ps2_vif1_parallel.h"
#include "ps2_runtime.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

const uint32_t g_ps2RecompiledFunctionTableBase = 0;
const uint32_t g_ps2RecompiledFunctionTableEnd = 0;
const uint32_t g_ps2RecompiledFunctionTableSlotCount = 0;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[1] = {};

namespace
{
    struct Batch
    {
        uint32_t pendingImage = 0;
        VIFRegisters vif{};
        VU1State vu{};
        std::vector<uint8_t> code, data, stream;
    };

    // Length in bytes of the command at `pos`, payload included.
    uint32_t commandBytes(const uint8_t *data, uint32_t pos, uint32_t cycle)
    {
        uint32_t cmd;
        std::memcpy(&cmd, data + pos, 4);
        const uint32_t op = (cmd >> 24) & 0x7Fu, imm = cmd & 0xFFFFu, num = (cmd >> 16) & 0xFFu;
        const uint32_t count = num ? num : 256u;
        if (op == 0x20u) return 8u;
        if (op == 0x30u || op == 0x31u) return 20u;
        if (op == 0x4Au) return 4u + count * 8u;
        if (op == 0x50u || op == 0x51u) return 4u + (imm ? imm : 65536u) * 16u;
        if ((op & 0x60u) == 0x60u)
        {
            const uint32_t vn = (op >> 2) & 3u, vl = op & 3u;
            const uint32_t bits = vl == 3u ? (vn == 3u ? 16u : (vn + 1u) * 16u) : (vn + 1u) * (32u >> vl);
            uint32_t cl = cycle & 0xFFu, wl = (cycle >> 8) & 0xFFu;
            cl = cl ? cl : 1u;
            wl = wl ? wl : 1u;
            uint32_t source = count;
            if (cl < wl)
                source = count / wl * cl + std::min(count % wl, cl);
            return 4u + ((source * ((bits + 7u) / 8u) + 3u) & ~3u);
        }
        return 4u;
    }

    struct Machine
    {
        std::unique_ptr<PS2Memory> memory = std::make_unique<PS2Memory>();
        GS gs;
        VU1Interpreter vu{VU1Interpreter::Unit::VU1};
        std::vector<uint64_t> packets;
        std::vector<std::vector<uint8_t>> raw;
        bool keepRaw = false, maskPadding = false;
        bool run = true;
        std::vector<uint32_t> only; // entries run when !run (the front's setup programs)
        uint64_t ran = 0;
        Machine()
        {
            memory->initialize();
            memory->setGifPacketCallback([this](const uint8_t *data, uint32_t size)
                                         {
                static const bool s_count = std::getenv("VIF1_REPLAY_TIME") != nullptr; // timing: no hashing
                if (s_count)
                {
                    packets.push_back(size);
                    return;
                }
                std::vector<uint8_t> masked;
                if (maskPadding) // PACKED ST: the GS ignores bits 96-127
                {
                    masked.assign(data, data + size);
                    for (uint32_t at = 0; at + 16 <= size;)
                    {
                        uint64_t tag, regs;
                        std::memcpy(&tag, data + at, 8);
                        std::memcpy(&regs, data + at + 8, 8);
                        at += 16;
                        const uint32_t nloop = tag & 0x7FFF, flg = (tag >> 58) & 3, nreg = ((tag >> 60) & 15) ? (tag >> 60) & 15 : 16;
                        if (flg != 0)
                            { at += flg == 1 ? (nloop * nreg * 8 + 15) & ~15u : nloop * 16; continue; }
                        for (uint32_t n = 0; n < nloop * nreg && at + 16 <= size; ++n, at += 16)
                            if (((regs >> ((n % nreg) * 4)) & 15) == 2)
                                std::memset(&masked[at + 12], 0, 4);
                    }
                    data = masked.data();
                }
                uint64_t h = 1469598103934665603ull ^ size;
                for (uint32_t i = 0; i + 8 <= size; i += 8) { uint64_t w; std::memcpy(&w, data + i, 8); h = (h ^ w) * 1099511628211ull; h ^= h >> 29; }
                packets.push_back(h);
                if (keepRaw) raw.emplace_back(data, data + size); });
            memory->setVu1MscalCallback([this](uint32_t pc, uint32_t top, uint32_t itop)
                                        { if (run || std::find(only.begin(), only.end(), pc) != only.end()) ++ran, vu.execute(memory->getVU1Code(), PS2_VU1_CODE_SIZE, memory->getVU1Data(), PS2_VU1_DATA_SIZE, gs, memory.get(), pc, top, itop, 65536); });
            memory->setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                        { if (run) vu.resume(memory->getVU1Code(), PS2_VU1_CODE_SIZE, memory->getVU1Data(), PS2_VU1_DATA_SIZE, gs, memory.get(), top, itop, 65536); });
        }
        void load(const Batch &b)
        {
            memory->vif1_regs = b.vif;
            memory->m_vif1PendingPath2ImageQwc = b.pendingImage;
            vu.state() = b.vu;
            std::memcpy(memory->m_vu1Data, b.data.data(), b.data.size());
            setCode(b.code.data());
        }
        void setCode(const uint8_t *code)
        {
            if (std::memcmp(memory->m_vu1Code, code, PS2_VU1_CODE_SIZE) != 0)
            {
                std::memcpy(memory->m_vu1Code, code, PS2_VU1_CODE_SIZE);
                memory->markVU1CodeModified();
            }
        }
    };
}

// VIF1_REPLAY_PIECES=<seed>: the stream as writeIORegister hands it over, large
// blocks held once and sent again, plus (seed not 0) cuts at random words, inside
// commands too: the packets must stay the same.
static void cutIntoPieces(const std::vector<uint8_t> &stream, PS2Memory::PendingTransfer &transfer)
{
    static uint32_t seed = static_cast<uint32_t>(std::atoi(std::getenv("VIF1_REPLAY_PIECES")));
    static const bool randomCuts = seed != 0u;
    const uint32_t size = static_cast<uint32_t>(stream.size());
    std::vector<uint32_t> cuts{0u};
    for (uint32_t pos = 0; pos + 4u <= size;)
    {
        uint32_t cmd;
        std::memcpy(&cmd, stream.data() + pos, 4);
        pos += 4u;
        const uint32_t payload = (cmd & 0xFFFFu) * 16u;
        if (((cmd >> 24) & 0x7Eu) == 0x50u && payload >= 512u && payload <= size - pos)
        {
            cuts.push_back(pos);
            pos += payload;
            cuts.push_back(pos);
        }
        else if (randomCuts && (seed = seed * 1664525u + 1013904223u) >> 21 == 0u)
            cuts.push_back(pos);
    }
    cuts.push_back(size);
    std::map<std::string, uint32_t> held;
    size_t repeats = 0;
    for (size_t i = 0; i + 1 < cuts.size(); ++i)
    {
        const uint32_t bytes = cuts[i + 1] - cuts[i];
        if (bytes == 0u)
            continue;
        const uint8_t *from = stream.data() + cuts[i];
        const auto [it, fresh] = held.emplace(std::string(reinterpret_cast<const char *>(from), bytes),
                                              static_cast<uint32_t>(transfer.chainData.size()));
        if (fresh)
            transfer.chainData.append(from, bytes);
        else
            ++repeats;
        transfer.pieces.push_back({it->second, bytes});
    }
    static int shown = 0;
    if (shown++ < 3)
        std::printf("   %.1f MB stream, %.1f MB held, %zu pieces, %zu repeats\n", size / 1e6, transfer.chainData.size() / 1e6,
                    transfer.pieces.size(), repeats);
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return 2;
    g_ps2VuCountEvery = 1u;
    ps2VuUseVuRoundingOnThisThread();
    // mode bits: 1 true registers, 2 true memory, 4 registers of the batch's first start of that entry
    const int mode = argc > 2 ? std::atoi(argv[2]) : 0;
    const bool keepWhy = std::getenv("VIF1_REPLAY_WHY") != nullptr;
    const bool keepMem = (mode & 2) != 0;
    const size_t maxBatches = argc > 3 && std::isdigit(static_cast<unsigned char>(argv[2][0])) ? std::strtoull(argv[3], nullptr, 10) : 1000000;
    std::vector<Batch> batches;
    FILE *f = std::fopen(argv[1], "rb");
    uint32_t header[4];
    while (f && batches.size() < maxBatches && std::fread(header, 16, 1, f) == 1 && header[0] == 0x42464956u)
    {
        Batch b;
        b.pendingImage = header[3];
        b.code.resize(PS2_VU1_CODE_SIZE);
        b.data.resize(PS2_VU1_DATA_SIZE);
        b.stream.resize(header[1]);
        if (std::fread(&b.vif, sizeof(b.vif), 1, f) != 1 || std::fread(&b.vu, sizeof(b.vu), 1, f) != 1 ||
            std::fread(b.code.data(), 1, b.code.size(), f) != b.code.size() ||
            std::fread(b.data.data(), 1, b.data.size(), f) != b.data.size() ||
            std::fread(b.stream.data(), 1, b.stream.size(), f) != b.stream.size())
            break;
        batches.push_back(std::move(b));
    }
    // vif1_replay <capture> between <pictures> [helpers]: the pictures in between
    // (PS2X_INTERP_T sets how far they are). At 1 every packet must be the real
    // one; at 0 the vertices must be where the last picture had them.
    if (argc > 2 && std::strcmp(argv[2], "between") == 0)
    {
        const unsigned count = argc > 3 ? std::atoi(argv[3]) : 1u, helpers = argc > 4 ? std::atoi(argv[4]) : 3u;
        Machine m;
        using Packets = std::vector<std::vector<uint8_t>>;
        Packets real, last;
        std::vector<Packets> layers(count);
        bool fromVu1 = false, usable = false;
        size_t cpuDraws = 0, batchIndex = 0;
        double tags[8] = {};
        m.memory->setGifPacketCallback([&](const uint8_t *data, uint32_t size)
                                       {
            if (fromVu1)
                real.emplace_back(data, data + size);
            else
                ++cpuDraws; });
        PS2Memory::InBetweenSink sink;
        sink.begin = [](unsigned, const Vif1ScreenMotion *) {};
        sink.source = [&](bool vu1) { fromVu1 = vu1; };
        sink.packet = [&](unsigned k, const uint8_t *data, uint32_t size) { layers[k].emplace_back(data, data + size); };
        sink.end = [&](unsigned, bool ok) { usable = ok; };
        m.memory->setInBetweenSink(sink);
        Vif1Parallel *parallel = nullptr;
        m.memory->setVif1ParallelFactory([&]() { auto p = std::make_unique<Vif1Parallel>(*m.memory, m.vu, m.gs, helpers); p->stopRecording(); parallel = p.get(); return p; });
        m.load(batches.front());
        // What a packet draws, its vertices' places apart, and these.
        const auto split = [](const std::vector<uint8_t> &packet, std::vector<std::array<int32_t, 3>> &places, bool withTexture)
        {
            uint64_t key = 1469598103934665603ull;
            const auto mix = [&](const void *p, size_t n) { for (size_t i = 0; i < n; ++i) key = (key ^ static_cast<const uint8_t *>(p)[i]) * 1099511628211ull; };
            for (size_t at = 0; at + 16 <= packet.size();)
            {
                uint64_t tag, regs;
                std::memcpy(&tag, &packet[at], 8);
                std::memcpy(&regs, &packet[at + 8], 8);
                mix(&packet[at], 16);
                at += 16;
                const uint32_t nloop = tag & 0x7FFF, nreg = ((tag >> 60) & 15) ? (tag >> 60) & 15 : 16;
                if (((tag >> 58) & 3) != 0)
                    break;
                for (uint32_t n = 0; n < nloop * nreg && at + 16 <= packet.size(); ++n, at += 16)
                {
                    const uint32_t reg = (regs >> ((n % nreg) * 4)) & 15;
                    int32_t w[4];
                    std::memcpy(w, &packet[at], 16);
                    if (reg == 4 || reg == 5)
                        places.push_back({w[0] & 0xFFFF, w[1] & 0xFFFF, reg == 4 ? (w[2] >> 4) & 0xFFFFFF : w[2]});
                    else if (reg != 2 || withTexture) // ST holds the perspective
                        mix(w, 16);
                }
            }
            return key;
        };
        g_ps2InBetweenPictures.store(count);
        double totalMs = 0.0;
        for (const Batch &b : batches)
        {
            real.clear();
            for (Packets &layer : layers)
                layer.clear();
            PS2Memory::PendingTransfer transfer;
            transfer.chainData.append(b.stream.data(), b.stream.size());
            const auto begin = std::chrono::steady_clock::now();
            m.memory->m_pendingVif1Transfers.push_back(std::move(transfer));
            m.memory->processPendingTransfers();
            m.memory->waitForAsyncVif1("replay");
            totalMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
            for (const auto &packet : real)
                for (size_t at = 0; at + 16 <= packet.size() && at < 16; at += 16)
                {
                    uint64_t tag;
                    std::memcpy(&tag, &packet[at], 8);
                    ++tags[(tag >> 58) & 3];
                }
            const Packets &layer = layers.front();
            size_t same = 0;
            for (size_t i = 0; i < std::min(layer.size(), real.size()); ++i)
                same += layer[i] == real[i];
            // Against the last picture: per packet the largest step of a vertex.
            const auto against = [&](const Packets &now, const char *what)
            {
                std::map<uint64_t, std::vector<const std::vector<uint8_t> *>> by;
                std::vector<std::array<int32_t, 3>> a, c;
                for (const auto &packet : last)
                    a.clear(), by[split(packet, a, false)].push_back(&packet);
                std::vector<int> steps;
                size_t none = 0;
                for (const auto &packet : now)
                {
                    a.clear();
                    const auto it = by.find(split(packet, a, false));
                    if (it == by.end()) { ++none; continue; }
                    int best = 1 << 30;
                    for (const auto *other : it->second)
                    {
                        c.clear();
                        split(*other, c, false);
                        int worst = 0;
                        for (size_t i = 0; i < std::min(a.size(), c.size()); ++i)
                            worst = std::max({worst, std::abs(a[i][0] - c[i][0]), std::abs(a[i][1] - c[i][1])});
                        best = std::min(best, worst);
                    }
                    steps.push_back(best);
                }
                std::sort(steps.begin(), steps.end());
                const auto q = [&](double f) { return steps.empty() ? 0.0 : steps[static_cast<size_t>(f * (steps.size() - 1))] / 16.0; };
                std::printf("   %s to the last picture: no such packet %zu of %zu; pixels p50 %.2f p90 %.2f p99 %.2f max %.2f\n", what, none, now.size(), q(0.5), q(0.9), q(0.99), q(1.0));
            };
            std::printf("picture %zu: %s, real %zu, between %zu, the same %zu\n", batchIndex++, usable ? "usable" : "cut", real.size(), layer.size(), same);
            if (!last.empty() && std::getenv("VIF1_REPLAY_LAST") != nullptr)
            {
                against(real, "real   ");
                against(layer, "between");
            }
            last = real;
        }
        const Vif1InBetween::Stats &st = parallel->inBetweenStats();
        std::printf("%.2f ms per picture; objects: still %.1f moved %.1f bones %.1f new %.1f per picture, cuts %llu\n", totalMs / batches.size(),
                    double(st.still) / st.pictures, double(st.moved) / st.pictures, double(st.bones) / st.pictures,
                    double(st.unmatched) / st.pictures, (unsigned long long)st.cuts);
        std::printf("tags: packed %.0f reglist %.0f image %.0f\n", tags[0], tags[1], tags[2]);
        return 0;
    }
    // vif1_replay <capture> threads <helpers> [passes]: the runtime's own path
    // (worker, lanes, GS queue) over consecutive batches, against one thread.
    if (argc > 2 && std::strcmp(argv[2], "threads") == 0)
    {
        const unsigned helpers = argc > 3 ? std::atoi(argv[3]) : 3u;
        const int passes = argc > 4 ? std::atoi(argv[4]) : 1;
        std::vector<uint64_t> reference;
        std::vector<size_t> referenceEnds, ends;
        for (unsigned h : {~0u, helpers}) // ~0: one piece
        {
            Machine m;
            m.maskPadding = true;
            if (h != ~0u)
                m.memory->setVif1ParallelFactory([&]() { auto p = std::make_unique<Vif1Parallel>(*m.memory, m.vu, m.gs, h); p->stopRecording(); return p; });
            m.load(batches.front());
            const auto begin = std::chrono::steady_clock::now();
            for (int pass = 0; pass < passes; ++pass)
                for (const Batch &b : batches)
                {
                    PS2Memory::PendingTransfer transfer;
                    if (h != ~0u && std::getenv("VIF1_REPLAY_PIECES") != nullptr)
                        cutIntoPieces(b.stream, transfer);
                    else
                        transfer.chainData.append(b.stream.data(), b.stream.size());
                    m.memory->m_pendingVif1Transfers.push_back(std::move(transfer));
                    m.memory->processPendingTransfers();
                    m.memory->waitForAsyncVif1("replay");
                    ends.push_back(m.packets.size());
                }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
            size_t wrong = 0;
            if (h == ~0u)
            {
                reference = m.packets;
                referenceEnds = ends;
            }
            else
                for (size_t i = 0; i < std::min(reference.size(), m.packets.size()); ++i)
                    wrong += reference[i] != m.packets[i];
            if (h != ~0u)
                for (size_t b = 0, from = 0, shown = 0; b < ends.size() && shown < 8; from = ends[b], ++b)
                {
                    const size_t have = ends[b] - from, refFrom = b ? referenceEnds[b - 1] : 0, want = referenceEnds[b] - refFrom;
                    size_t k = 0;
                    while (k < have && k < want && m.packets[from + k] == reference[refFrom + k])
                        ++k;
                    if (k != want || have != want)
                        std::printf("   batch %zu: %zu packets (want %zu), first wrong %zu\n", b, have, want, k), ++shown;
                }
            ends.clear();
            std::printf("compiled %llu interpreted %llu\n", (unsigned long long)g_ps2Vu1CompiledCalls.load(), (unsigned long long)g_ps2Vu1InterpretedCalls.load());
            if (m.memory->m_vif1Parallel)
            {
                const auto &st = m.memory->m_vif1Parallel->stats();
                std::printf("parallel batches %llu tasks %llu; one piece %llu, recordings %llu\n", (unsigned long long)st.batches,
                            (unsigned long long)st.tasks, (unsigned long long)st.onePiece, (unsigned long long)st.recordings);
            }
            if (h == ~0u) // for comparing builds
            {
                uint64_t all = 1469598103934665603ull;
                for (uint64_t packet : m.packets)
                    all = (all ^ packet) * 1099511628211ull, all ^= all >> 29;
                std::printf("packets hash %016llx\n", static_cast<unsigned long long>(all));
            }
            std::printf("%d helpers: %.2f ms per batch, %zu packets, %zu differ%s\n", static_cast<int>(h), ms / passes / batches.size(),
                        m.packets.size(), wrong, m.packets.size() != reference.size() ? " (COUNT DIFFERS)" : "");
        }
        return 0;
    }
    Machine serial, front, lane, probe;
    front.run = false;
    for (int a = 4; a < argc; ++a)
        front.only.push_back(static_cast<uint32_t>(std::strtoul(argv[a], nullptr, 16)));
    struct Stat { uint64_t starts = 0, tried = 0, same = 0, cont = 0; };
    std::map<uint32_t, Stat> entries;
    uint64_t bytes = 0, mpgs = 0, mscals = 0, mscnts = 0, commands = 0, badCode = 0;
    uint32_t seed = 12345;
    size_t index = 0;
    for (const Batch &b : batches)
    {
        bytes += b.stream.size();
        // Command starts, with the packet count of the one-piece run at each program start.
        struct Start { uint32_t pos, entry; size_t packets; VU1State vu; std::vector<uint8_t> mem; };
        std::vector<Start> starts;
        serial.load(b);
        serial.packets.clear();
        uint32_t pos = 0, from = 0;
        const uint8_t *s = b.stream.data();
        const uint32_t size = static_cast<uint32_t>(b.stream.size());
        while (pos + 4 <= size)
        {
            uint32_t cmd;
            std::memcpy(&cmd, s + pos, 4);
            const uint32_t op = (cmd >> 24) & 0x7Fu;
            ++commands;
            mpgs += op == 0x4Au;
            mscnts += op == 0x17u;
            if (op == 0x14u || op == 0x15u)
            {
                if (pos != from) // up to here in one go, so that the cycle register is current
                    serial.memory->processVIF1Data(s + from, pos - from);
                from = pos;
                starts.push_back({pos, (cmd & 0xFFFFu) * 8u, serial.packets.size(), serial.vu.state(), {}});
                if (keepMem || keepWhy) starts.back().mem.assign(serial.memory->m_vu1Data, serial.memory->m_vu1Data + PS2_VU1_DATA_SIZE);
                ++mscals;
            }
            uint32_t cycle = serial.memory->vif1_regs.cycle;
            if (op == 0x01u) // STCYCL: keep the scan's cycle current
            {
                serial.memory->processVIF1Data(s + from, pos + 4 - from);
                from = pos + 4;
            }
            pos += commandBytes(s, pos, cycle);
        }
        if (from < size)
            serial.memory->processVIF1Data(s + from, size - from);
        const std::vector<uint64_t> truth = serial.packets;
        // Front: VIF only, up to each start; from there a lane runs to the next start of the same entry.
        front.load(b);
        uint32_t frontPos = 0;
        for (size_t i = 0; i < starts.size(); ++i)
        {
            Stat &st = entries[starts[i].entry];
            ++st.starts;
            if (starts[i].pos != frontPos)
                front.memory->processVIF1Data(s + frontPos, starts[i].pos - frontPos);
            frontPos = starts[i].pos;
            size_t j = i + 1;
            while (j < starts.size() && starts[j].entry != starts[i].entry)
                ++j;
            if (j - i > 400)
                j = i + 400;
            const uint32_t end = j < starts.size() ? starts[j].pos : size;
            lane.memory->vif1_regs = front.memory->vif1_regs;
            lane.memory->m_vif1PendingPath2ImageQwc = front.memory->m_vif1PendingPath2ImageQwc;
            std::memcpy(lane.memory->m_vu1Data, front.memory->m_vu1Data, PS2_VU1_DATA_SIZE);
            lane.setCode(front.memory->m_vu1Code);
            VU1State &vs = lane.vu.state();
            for (auto &reg : vs.vf)
                for (float &v : reg)
                {
                    seed = seed * 1664525u + 1013904223u;
                    v = static_cast<float>(static_cast<int32_t>(seed)) * 1e-5f;
                }
            for (int32_t &v : vs.vi)
                v = (seed = seed * 1664525u + 1013904223u) >> 18;
            vs.vi[0] = 0;
            for (float &v : vs.acc) v = 7.25f;
            vs.q = 3.5f; vs.p = 1.5f; vs.i = 9.0f; vs.clip = 0x5A5A5A; vs.mac = 0; vs.status = 0;
            if (mode & 1)
                vs = starts[i].vu;
            if (mode & 4)
                for (const Start &first : starts)
                    if (first.entry == starts[i].entry)
                    {
                        vs = first.vu;
                        break;
                    }
            if (keepMem)
                std::memcpy(lane.memory->m_vu1Data, starts[i].mem.data(), PS2_VU1_DATA_SIZE);
            lane.packets.clear();
            lane.memory->processVIF1Data(s + starts[i].pos, end - starts[i].pos);
            const size_t want = (j < starts.size() ? starts[j].packets : truth.size()) - starts[i].packets;
            ++st.tried;
            if (starts[i].entry == 0x1E0u && std::getenv("VIF1_REPLAY_WHY") != nullptr &&
                !(lane.packets.size() == want && std::equal(lane.packets.begin(), lane.packets.end(), truth.begin() + starts[i].packets)))
            {
                size_t bad = 0;
                while (bad < std::min(want, lane.packets.size()) && lane.packets[bad] == truth[starts[i].packets + bad])
                    ++bad;
                if (keepWhy)
                {
                    std::string which;
                    std::vector<uint32_t> differ;
                    for (uint32_t q = 0; q < 1024; ++q)
                        if (std::memcmp(front.memory->m_vu1Data + q * 16, starts[i].mem.data() + q * 16, 16) != 0)
                            differ.push_back(q);
                    for (uint32_t q : differ)
                    {
                        Machine &m = probe;
                        m.memory->vif1_regs = front.memory->vif1_regs;
                        std::memcpy(m.memory->m_vu1Data, starts[i].mem.data(), PS2_VU1_DATA_SIZE);
                        std::memcpy(m.memory->m_vu1Data + q * 16, front.memory->m_vu1Data + q * 16, 16);
                        m.setCode(front.memory->m_vu1Code);
                        m.vu.state() = starts[i].vu;
                        m.packets.clear();
                        m.memory->processVIF1Data(s + starts[i].pos, end - starts[i].pos);
                        if (!(m.packets.size() == want && std::equal(m.packets.begin(), m.packets.end(), truth.begin() + starts[i].packets)))
                            which += " " + std::to_string(q);
                    }
                    // The packet itself: the true run against this one.
                    lane.raw.clear(); probe.raw.clear();
                    lane.keepRaw = probe.keepRaw = true;
                    for (Machine *m : {&probe, &lane})
                    {
                        m->memory->vif1_regs = front.memory->vif1_regs;
                        std::memcpy(m->memory->m_vu1Data, m == &probe ? starts[i].mem.data() : front.memory->m_vu1Data, PS2_VU1_DATA_SIZE);
                        m->setCode(front.memory->m_vu1Code);
                        m->vu.state() = starts[i].vu;
                        m->memory->processVIF1Data(s + starts[i].pos, end - starts[i].pos);
                    }
                    lane.keepRaw = probe.keepRaw = false;
                    for (size_t k = 0; k < probe.raw.size(); ++k)
                        if (probe.raw[k] != lane.raw[k])
                        {
                            const auto &a = probe.raw[k], &b2 = lane.raw[k];
                            std::printf("packet %zu of %zu bytes, tag %016llx %016llx\n", k, a.size(), *(const unsigned long long *)a.data(), *(const unsigned long long *)(a.data() + 8));
                            for (size_t q = 0; q + 16 <= a.size(); q += 16)
                                if (std::memcmp(&a[q], &b2[q], 16) != 0)
                                    std::printf("   qword %zu: true %016llx %016llx  lane %016llx %016llx\n", q / 16, *(const unsigned long long *)&a[q], *(const unsigned long long *)&a[q + 8], *(const unsigned long long *)&b2[q], *(const unsigned long long *)&b2[q + 8]);
                        }
                    std::printf("%zu quadwords differ, needed:%s\n", differ.size(), which.c_str());
                }
                std::printf("batch %zu start %zu of %zu: packets %zu (want %zu), first wrong %zu; programs:", index, i, starts.size(), lane.packets.size(), want, bad);
                for (size_t k = i >= 6 ? i - 6 : 0; k < std::min(j + 1, i + 14); ++k)
                    std::printf(" %s%x(%zu)", k == i ? "[*]" : k == j ? "|" : "", starts[k].entry, starts[k].packets - starts[i].packets);
                std::printf("\n");
            }
            st.same += lane.packets.size() == want && std::equal(lane.packets.begin(), lane.packets.end(), truth.begin() + starts[i].packets);
        }
        // Does what VIF alone wrote carry over as the next batch's starting memory?
        (void)badCode;
        ++index;
    }
    std::printf("%zu batches, %.1f KB, %.0f commands, %.1f MPG, %.1f MSCAL, %.1f MSCNT per batch\n", batches.size(),
                bytes / 1024.0 / batches.size(), double(commands) / batches.size(), double(mpgs) / batches.size(),
                double(mscals) / batches.size(), double(mscnts) / batches.size());
    for (auto &[entry, st] : entries)
        std::printf("  entry 0x%04x: %8.1f per batch, independent %llu of %llu\n", entry, double(st.starts) / batches.size(),
                    (unsigned long long)st.same, (unsigned long long)st.tried);
    std::printf("front ran %.1f programs per batch\n", double(front.ran) / batches.size());
    return 0;
}
