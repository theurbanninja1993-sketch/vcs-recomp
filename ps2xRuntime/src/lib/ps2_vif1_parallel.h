#pragma once
// VU1 on several threads (see ps2_vif1_parallel.cpp).
#include "ps2_vif1_inbetween.h"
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
        uint32_t program = 0;           // programs of the task begun when it was sent
    };
    std::vector<uint8_t> data;
    std::vector<Entry> entries;
    uint32_t program = 0;   // while it is filled
    bool inBetween = false; // of a picture in between: VU1's own packets only

    // The same stretch of the stream for the pictures in between (see
    // ps2_vif1_inbetween.h), and how the camera moved for them.
    unsigned layers = 0;
    std::array<std::unique_ptr<Vif1PacketBundle>, Vif1InBetween::kMaxPictures> layer;
    std::array<Vif1ScreenMotion, Vif1InBetween::kMaxPictures> motion;
};

class Vif1Parallel
{
public:
    using Segment = Vif1Stretch;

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
    // As the last run() found it: pictures in between made for the batch, and
    // whether they are of any use (not across a cut).
    unsigned inBetweenPictures() const;
    bool inBetweenUsable() const;

    struct Stats
    {
        uint64_t batches = 0, tasks = 0, onePiece = 0, recordings = 0;
    };
    // Pictures in between for the batches to come: how many, and how far each
    // is from the last picture (0) to the new one (1).
    void setInBetween(unsigned count, const float *fractions, double vblanks = 1.0, uint64_t tick = 0);
    const Vif1InBetween::Stats &inBetweenStats() const;
    void stopRecording(); // never fall back to one piece to record programs (tools)
    const Stats &stats() const; // worker thread, or when it is idle

    // Called back by PS2Memory::processVIF1Data on the front's pass.
    void beforeProgram(uint32_t startPC, const uint8_t *command);
    void program(uint32_t startPC, uint32_t top, uint32_t itop);
    // The stream is about to write `count` quadwords of VU1 memory from
    // `address` on, `wl` of every `cl`.
    void wrote(uint32_t address, uint32_t count, uint32_t cl, uint32_t wl);

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
