// VU1 on several threads.
//
// The stories games send VU1 a frame's geometry as one VIF1 stream: a few
// set-up programs, then object after object - matrices and vertices unpacked to
// VU1 memory, a set-up program (0x1E0) and runs of the transform program (0x30,
// ~90% of the time) that XGKICK their packets to the GS. Objects do not depend
// on each other, so the stream can be cut before an object and the pieces run
// side by side, as long as each piece starts from the right VU1 memory.
//
// The worker thread is the front: it walks the whole stream once, doing what
// VIF does (unpacks, registers, microcode) and running every program except the
// transform program, with their packets dropped. At a cut it snapshots VIF
// registers, VU1 memory, microcode and VU registers; that is a task. Tasks run
// complete - every command, every program - on lanes (helper threads, and the
// front itself when it is done walking), each with a VU1 and a memory of its
// own, and their packets go to the GS queue in stream order.
//
// What a task cannot see is what earlier runs of the transform program left in
// VU1 memory, and VU registers of earlier objects. tools/vif1_replay checks on
// recorded streams that nothing sent to the GS depends on either: every object
// start was exact, up to bits 96-127 of a PACKED ST word (the GS ignores them;
// the games leave stale memory there).
#include "ps2_vif1_parallel.h"

#include "ThreadNaming.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_vu1.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

namespace
{
    constexpr uint32_t kTransformProgram = 0x30u;
    constexpr uint32_t kObjectProgram = 0x1E0u;
    // Transform runs per task: about a quarter of a millisecond, long against
    // the ~20 KB of state a task starts with, short against a frame.
    constexpr uint32_t kRunsPerTask = 48u;
    // A program with no compiled version, or one that can be compiled better, is
    // recorded for the launcher's Optimize only when a batch runs in one piece
    // (the MSCAL callback in ps2_runtime.cpp): so many batches, so many times.
    constexpr uint32_t kRecordingBatches = 30u;
    constexpr uint32_t kRecordings = 6u;
}

struct Vif1Parallel::Impl
{
    struct Code
    {
        std::vector<uint8_t> bytes;
    };

    struct Task
    {
        VIFRegisters vif{};
        VU1State vu{};
        uint32_t pendingImage = 0;
        bool pendingHl = false;
        bool path3Masked = false;
        std::shared_ptr<const Code> code;
        std::vector<uint8_t> data = std::vector<uint8_t>(PS2_VU1_DATA_SIZE);
        std::vector<Segment> segments;
        std::unique_ptr<Vif1PacketBundle> packets;
        bool done = false;
    };

    struct Lane
    {
        std::unique_ptr<PS2Memory> memory;
        std::unique_ptr<VU1Interpreter> vu1;
        std::thread thread;
    };

    PS2Memory &memory;
    VU1Interpreter &vu1;
    GS &gs;
    std::vector<std::unique_ptr<Lane>> lanes; // the last one is the worker's

    std::mutex mutex;
    std::condition_variable workCv; // helpers: a task is ready
    std::condition_variable doneCv; // the worker: everything is published
    std::deque<std::unique_ptr<Task>> tasks; // in stream order, published from the front
    size_t nextTask = 0;                     // first of `tasks` nobody took
    std::vector<std::unique_ptr<Task>> freeTasks;
    unsigned sleeping = 0;
    bool stop = false;

    // The front's walk (worker thread only).
    std::unique_ptr<Task> open; // the task being cut
    const uint8_t *segmentStart = nullptr;
    uint32_t openRuns = 0;
    Stats stats;
    std::shared_ptr<const Code> code;
    uint64_t codeGeneration = ~0ull;
    uint32_t serialBatches = 0;
    std::atomic<bool> toRecord{false};
    uint32_t recordings = kRecordings;
    const uint8_t *transferBegin = nullptr, *transferEnd = nullptr;

    Impl(PS2Memory &memoryRef, VU1Interpreter &vu1Ref, GS &gsRef) : memory(memoryRef), vu1(vu1Ref), gs(gsRef) {}

    std::unique_ptr<Lane> makeLane()
    {
        auto lane = std::make_unique<Lane>();
        lane->memory = std::make_unique<PS2Memory>(PS2Memory::Vif1LaneTag{});
        lane->vu1 = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
        Lane *const l = lane.get();
        const auto finished = [this, l]()
        {
            if (l->vu1->leftCompiledLastRun() || !l->vu1->ranCompiledLastRun() || l->vu1->ranRegionLastRun())
                toRecord.store(true, std::memory_order_relaxed);
        };
        lane->memory->setVu1MscalCallback([this, l, finished](uint32_t pc, uint32_t top, uint32_t itop)
                                          {
                                              l->vu1->execute(l->memory->getVU1Code(), PS2_VU1_CODE_SIZE, l->memory->getVU1Data(),
                                                              PS2_VU1_DATA_SIZE, gs, l->memory.get(), pc, top, itop, 65536);
                                              finished(); });
        lane->memory->setVu1MscntCallback([this, l](uint32_t top, uint32_t itop)
                                          { l->vu1->resume(l->memory->getVU1Code(), PS2_VU1_CODE_SIZE, l->memory->getVU1Data(),
                                                           PS2_VU1_DATA_SIZE, gs, l->memory.get(), top, itop, 65536); });
        return lane;
    }

    // Starts a task at the front's present state.
    void openTask()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!freeTasks.empty())
            {
                open = std::move(freeTasks.back());
                freeTasks.pop_back();
            }
        }
        if (!open)
            open = std::make_unique<Task>();
        if (!open->packets)
            open->packets = memory.takeVif1Bundle();
        open->done = false;
        open->segments.clear();
        memory.saveVif1LaneState(open->vif, open->pendingImage, open->pendingHl, open->path3Masked);
        open->vu = vu1.state();
        std::memcpy(open->data.data(), memory.getVU1Data(), PS2_VU1_DATA_SIZE);
        const uint64_t generation = memory.getVU1CodeGeneration();
        if (generation != codeGeneration || !code)
        {
            auto snapshot = std::make_shared<Code>();
            snapshot->bytes.assign(memory.getVU1Code(), memory.getVU1Code() + PS2_VU1_CODE_SIZE);
            code = std::move(snapshot);
            codeGeneration = generation;
        }
        open->code = code;
        openRuns = 0;
    }

    void closeTask()
    {
        if (!open)
            return;
        if (open->segments.empty())
        {
            std::lock_guard<std::mutex> lock(mutex);
            freeTasks.push_back(std::move(open));
            return;
        }
        ++stats.tasks;
        bool wake;
        {
            std::lock_guard<std::mutex> lock(mutex);
            tasks.push_back(std::move(open));
            wake = sleeping != 0u;
        }
        if (wake)
            workCv.notify_one();
    }

    void runTask(Lane &lane, Task &task)
    {
        lane.memory->loadVif1LaneState(task.vif, task.pendingImage, task.pendingHl, task.path3Masked, task.code->bytes.data(),
                                       task.data.data(), task.packets.get());
        lane.vu1->state() = task.vu;
        for (const Segment &segment : task.segments)
        {
            lane.memory->setVif1Stable(segment.data, segment.size);
            lane.memory->processVIF1Data(segment.data, segment.size);
        }
        lane.memory->endVif1LaneTask();
    }

    // Takes the next task and runs it. False: none left to take.
    bool runNext(Lane &lane, std::unique_lock<std::mutex> &lock)
    {
        if (nextTask >= tasks.size())
            return false;
        Task *const task = tasks[nextTask++].get();
        lock.unlock();
        runTask(lane, *task);
        lock.lock();
        task->done = true;
        bool published = false;
        while (!tasks.empty() && tasks.front()->done)
        {
            std::unique_ptr<Task> ready = std::move(tasks.front());
            tasks.pop_front();
            --nextTask;
            memory.publishVif1Bundle(std::move(ready->packets)); // under the lock: in stream order
            ready->code.reset();
            freeTasks.push_back(std::move(ready));
            published = true;
        }
        if (published && tasks.empty())
            doneCv.notify_all();
        return true;
    }

    void helperLoop(Lane &lane)
    {
        ThreadNaming::SetCurrentThreadName("Vu1Lane");
        ps2VuUseVuRoundingOnThisThread();
        std::unique_lock<std::mutex> lock(mutex);
        while (!stop)
            if (!runNext(lane, lock))
            {
                ++sleeping;
                workCv.wait(lock, [this]() { return stop || nextTask < tasks.size(); });
                --sleeping;
            }
    }
};

void Vif1Parallel::stopRecording()
{
    m->recordings = 0u;
}

const Vif1Parallel::Stats &Vif1Parallel::stats() const
{
    return m->stats;
}

unsigned Vif1Parallel::defaultHelpers()
{
    if (const char *env = std::getenv("PS2X_VU1_LANES"))
        return static_cast<unsigned>(std::clamp(std::atoi(env), 0, 8));
    // The game thread, this worker, the GS frontend and the renderer each want
    // a core of their own already.
    const unsigned threads = std::thread::hardware_concurrency();
    return threads >= 12u ? 3u : threads >= 8u ? 2u : threads >= 6u ? 1u : 0u;
}

Vif1Parallel::Vif1Parallel(PS2Memory &memory, VU1Interpreter &vu1, GS &gs, unsigned helpers)
    : m(std::make_unique<Impl>(memory, vu1, gs))
{
    for (unsigned i = 0; i <= helpers; ++i)
        m->lanes.push_back(m->makeLane());
    for (unsigned i = 0; i < helpers; ++i)
        m->lanes[i]->thread = std::thread([this, i]() { m->helperLoop(*m->lanes[i]); });
}

Vif1Parallel::~Vif1Parallel()
{
    {
        std::lock_guard<std::mutex> lock(m->mutex);
        m->stop = true;
    }
    m->workCv.notify_all();
    for (auto &lane : m->lanes)
        if (lane->thread.joinable())
            lane->thread.join();
}

void Vif1Parallel::beforeProgram(uint32_t startPC, const uint8_t *command)
{
    if (startPC == kTransformProgram)
        ++m->openRuns;
    if (startPC != kObjectProgram || m->openRuns < kRunsPerTask)
        return;
    // Outside the transfer: a command split across transfers, joined in a
    // buffer of its own. No cut there; the lanes join it themselves.
    if (command < m->transferBegin || command >= m->transferEnd)
        return;
    if (command != m->segmentStart)
        m->open->segments.push_back({m->segmentStart, static_cast<uint32_t>(command - m->segmentStart)});
    m->segmentStart = command;
    m->closeTask();
    m->openTask();
}

void Vif1Parallel::program(uint32_t startPC, uint32_t top, uint32_t itop)
{
    if (startPC != kTransformProgram)
        m->vu1.execute(m->memory.getVU1Code(), PS2_VU1_CODE_SIZE, m->memory.getVU1Data(), PS2_VU1_DATA_SIZE, m->gs, &m->memory,
                       startPC, top, itop, 65536);
}

bool Vif1Parallel::run(const std::vector<Segment> &stream)
{
    if (m->serialBatches != 0u)
    {
        --m->serialBatches;
        ++m->stats.onePiece;
        return false;
    }
    if (m->memory.vif1CommandPending()) // a command split across batches
        return false;
    m->memory.publishGsWork(false); // what the worker gathered so far comes first
    m->memory.waitForVif1BundleSpace();
    m->memory.setVif1Front(this);
    m->openTask();
    for (size_t i = 0; i < stream.size(); ++i)
    {
        m->segmentStart = m->transferBegin = stream[i].data;
        m->transferEnd = stream[i].data + stream[i].size;
        m->memory.processVIF1Data(stream[i].data, stream[i].size);
        const uint32_t left = static_cast<uint32_t>(stream[i].data + stream[i].size - m->segmentStart);
        if (left != 0u)
            m->open->segments.push_back({m->segmentStart, left});
    }
    m->closeTask();
    m->memory.setVif1Front(nullptr);
    std::unique_lock<std::mutex> lock(m->mutex);
    while (m->runNext(*m->lanes.back(), lock))
    {
    }
    m->doneCv.wait(lock, [this]() { return m->tasks.empty(); });
    lock.unlock();
    ++m->stats.batches;
    if (m->toRecord.exchange(false, std::memory_order_relaxed) && m->recordings != 0u)
    {
        --m->recordings;
        ++m->stats.recordings;
        m->serialBatches = kRecordingBatches;
    }
    return true;
}
