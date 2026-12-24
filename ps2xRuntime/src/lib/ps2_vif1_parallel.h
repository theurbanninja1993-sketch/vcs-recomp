#pragma once
// VU1 on several threads (see ps2_vif1_parallel.cpp).
#include "runtime/ps2_memory.h"

#include <cstdint>
#include <memory>
#include <vector>

class VU1Interpreter;
class GS;

// GIF packets of one task, in order, in one buffer.
struct Vif1PacketBundle
{
    struct Entry
    {
        uint32_t offset = 0, size = 0;
        GifPathId path = GifPathId::Path1;
        bool drain = true;
        bool path2DirectHl = false;
        bool flushMaskedPath3 = false; // no packet: a MSKPATH3 that lifts the mask
        bool last = false;              // image: its end
        const uint8_t *image = nullptr; // PS2Memory::submitGifImage: `size` bytes there, none in `data`
    };
    std::vector<uint8_t> data;
    std::vector<Entry> entries;
};

class Vif1Parallel
{
public:
    // A stretch of the stream, contiguous in a transfer's buffer.
    struct Segment
    {
        const uint8_t *data;
        uint32_t size;
    };

    // helpers: threads besides the worker itself.
    Vif1Parallel(PS2Memory &memory, VU1Interpreter &vu1, GS &gs, unsigned helpers);
    ~Vif1Parallel();
    Vif1Parallel(const Vif1Parallel &) = delete;
    Vif1Parallel &operator=(const Vif1Parallel &) = delete;

    // Helpers for this machine (PS2X_VU1_LANES=<n> forces it; 0: none).
    static unsigned defaultHelpers();

    // On the VIF1 worker: runs a batch's stream and queues its packets in
    // order. False: not run at all, the caller runs it in one piece.
    bool run(const std::vector<Segment> &stream);

    struct Stats
    {
        uint64_t batches = 0, tasks = 0, onePiece = 0, recordings = 0;
    };
    void stopRecording(); // never fall back to one piece to record programs (tools)
    const Stats &stats() const; // worker thread, or when it is idle

    // Called back by PS2Memory::processVIF1Data on the front's pass.
    void beforeProgram(uint32_t startPC, const uint8_t *command);
    void program(uint32_t startPC, uint32_t top, uint32_t itop);

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
