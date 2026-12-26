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
//
// Pictures in between (ps2_vif1_inbetween.h) are the same stream again with
// other matrices: a VU1 memory and registers of their own ("layers") that get
// every write of the stream too, and the set-up programs run on them as well,
// with the matrices put in before. At a cut each layer is a task of its own
// beside the real one, over the same stretch of the stream.
#include "ps2_vif1_parallel.h"

#include "ThreadNaming.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_vu1.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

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
        unsigned group = 1; // the real picture's: tasks from here on that go to the GS together
        std::vector<Vif1InBetween::Patch> patches; // in between: what to put in, before which program
        std::vector<float> values;
    };

    struct Layer
    {
        std::vector<uint8_t> data = std::vector<uint8_t>(PS2_VU1_DATA_SIZE);
        std::unique_ptr<VU1Interpreter> vu1 = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
        std::unique_ptr<Task> open;
    };

    struct Lane
    {
        std::unique_ptr<PS2Memory> memory;
        std::unique_ptr<VU1Interpreter> vu1;
        std::thread thread;
        Task *task = nullptr;
        size_t patch = 0; // the next of the task's

        void beginProgram()
        {
            const uint32_t program = ++task->packets->program;
            for (; patch < task->patches.size() && task->patches[patch].program == program; ++patch)
            {
                const Vif1InBetween::Patch &p = task->patches[patch];
                putIn(memory->getVU1Data(), p, task->values.data());
            }
        }
    };

    static void putIn(uint8_t *data, const Vif1InBetween::Patch &patch, const float *values)
    {
        for (uint32_t q = 0; q < patch.qwords; ++q)
            std::memcpy(data + ((patch.address + q) & 0x3FFu) * 16u, values + patch.first + q * 4u, 16u);
    }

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
    const Segment *transfer = nullptr, *streamEnd = nullptr; // in run()'s stream

    // Pictures in between.
    Vif1InBetween inBetween;
    std::array<Layer, Vif1InBetween::kMaxPictures> layers;
    unsigned layersWanted = 0, layersOn = 0;
    double vblanks = 1.0; // since the last picture
    uint64_t tick = 0;
    std::array<float, Vif1InBetween::kMaxPictures> fractions{};
    bool usable = false;
    std::array<uint64_t, 16> written{}; // quadwords of VU1 memory the layers do not have yet
    uint32_t openPrograms = 0;
    const uint8_t *command = nullptr;
    std::vector<Vif1InBetween::Patch> patches; // of the open task
    std::array<std::vector<float>, Vif1InBetween::kMaxPictures> values;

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
                                              l->beginProgram();
                                              l->vu1->execute(l->memory->getVU1Code(), PS2_VU1_CODE_SIZE, l->memory->getVU1Data(),
                                                              PS2_VU1_DATA_SIZE, gs, l->memory.get(), pc, top, itop, 65536);
                                              finished(); });
        lane->memory->setVu1MscntCallback([this, l](uint32_t top, uint32_t itop)
                                          { l->vu1->resume(l->memory->getVU1Code(), PS2_VU1_CODE_SIZE, l->memory->getVU1Data(),
                                                           PS2_VU1_DATA_SIZE, gs, l->memory.get(), top, itop, 65536); });
        return lane;
    }

    // A task that starts with these registers and this memory.
    std::unique_ptr<Task> newTask(const VU1State &state, const uint8_t *data)
    {
        std::unique_ptr<Task> task;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!freeTasks.empty())
            {
                task = std::move(freeTasks.back());
                freeTasks.pop_back();
            }
        }
        if (!task)
            task = std::make_unique<Task>();
        if (!task->packets)
            task->packets = memory.takeVif1Bundle();
        task->packets->program = 0u;
        task->packets->inBetween = false;
        task->packets->layers = 0u;
        task->done = false;
        task->group = 1u;
        task->segments.clear();
        task->patches.clear();
        task->values.clear();
        memory.saveVif1LaneState(task->vif, task->pendingImage, task->pendingHl, task->path3Masked);
        task->vu = state;
        std::memcpy(task->data.data(), data, PS2_VU1_DATA_SIZE);
        return task;
    }

    // Starts a task at the front's present state.
    void openTask()
    {
        open = newTask(vu1.state(), memory.getVU1Data());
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
        openPrograms = 0u;
        patches.clear();
        if (layersOn != 0u)
            bringLayersUp();
        for (unsigned k = 0; k < layersOn; ++k)
        {
            values[k].clear();
            layers[k].open = newTask(layers[k].vu1->state(), layers[k].data.data());
            layers[k].open->packets->inBetween = true;
            layers[k].open->code = code;
        }
    }

    // Gives the layers what the stream has written since the last time.
    void bringLayersUp()
    {
        const uint8_t *const from = memory.getVU1Data();
        for (uint32_t word = 0; word < written.size(); ++word)
        {
            uint64_t bits = written[word];
            written[word] = 0u;
            while (bits != 0u)
            {
                const uint32_t first = static_cast<uint32_t>(std::countr_zero(bits));
                const uint32_t count = static_cast<uint32_t>(std::countr_one(bits >> first));
                const size_t at = (word * 64u + first) * 16u;
                for (unsigned k = 0; k < layersOn; ++k)
                    std::memcpy(layers[k].data.data() + at, from + at, count * 16u);
                bits &= count == 64u ? 0u : ~(((1ull << count) - 1u) << first);
            }
        }
    }

    void closeTask()
    {
        if (!open)
            return;
        if (open->segments.empty())
        {
            std::lock_guard<std::mutex> lock(mutex);
            freeTasks.push_back(std::move(open));
            for (unsigned k = 0; k < layersOn; ++k)
                freeTasks.push_back(std::move(layers[k].open));
            return;
        }
        ++stats.tasks;
        open->group = 1u + layersOn;
        open->packets->layers = layersOn;
        for (unsigned k = 0; k < layersOn; ++k)
        {
            Task &layer = *layers[k].open;
            layer.segments = open->segments;
            layer.patches = patches;
            std::swap(layer.values, values[k]);
            Vif1ScreenMotion &motion = open->packets->motion[k];
            motion = inBetween.screenMotion(k);
            motion.at = fractions[k];
            motion.tick = tick;
        }
        unsigned wake;
        {
            std::lock_guard<std::mutex> lock(mutex);
            tasks.push_back(std::move(open));
            for (unsigned k = 0; k < layersOn; ++k)
                tasks.push_back(std::move(layers[k].open));
            wake = std::min(sleeping, 1u + layersOn);
        }
        for (; wake != 0u; --wake)
            workCv.notify_one();
    }

    void runTask(Lane &lane, Task &task)
    {
        lane.memory->loadVif1LaneState(task.vif, task.pendingImage, task.pendingHl, task.path3Masked, task.code->bytes.data(),
                                       task.data.data(), task.packets.get());
        lane.vu1->state() = task.vu;
        lane.task = &task;
        lane.patch = 0u;
        for (const Segment &segment : task.segments)
        {
            lane.memory->setVif1Stable(segment.data, segment.size);
            lane.memory->processVIF1Data(segment.data, segment.size);
        }
        lane.memory->endVif1LaneTask();
        if (task.packets->inBetween)
            for (const Vif1PacketBundle::Entry &entry : task.packets->entries)
                if (entry.image == nullptr && entry.size != 0u)
                    Vif1InBetween::dropBroken(task.packets->data.data() + entry.offset, entry.size);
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
        const auto groupDone = [this]()
        {
            if (tasks.empty())
                return false;
            for (unsigned i = 0; i < tasks.front()->group; ++i)
                if (!tasks[i]->done)
                    return false;
            return true;
        };
        while (groupDone())
        {
            const unsigned group = tasks.front()->group;
            for (unsigned i = 1; i < group; ++i)
                tasks.front()->packets->layer[i - 1u] = std::move(tasks[i]->packets);
            memory.publishVif1Bundle(std::move(tasks.front()->packets)); // under the lock: in stream order
            for (unsigned i = 0; i < group; ++i)
            {
                std::unique_ptr<Task> ready = std::move(tasks.front());
                tasks.pop_front();
                --nextTask;
                ready->code.reset();
                freeTasks.push_back(std::move(ready));
            }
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
    // Outside the transfer: see below; what follows it is not known.
    m->command = command >= m->transferBegin && command < m->transferEnd ? command : nullptr;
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
    ++m->openPrograms;
    if (startPC == kTransformProgram)
        return;
    if (m->layersOn != 0u)
    {
        m->bringLayersUp();
        const size_t first = m->patches.size();
        m->inBetween.beforeProgram(startPC, top, m->memory.getVU1Data(), {m->command, m->transfer, m->streamEnd}, m->patches, m->values);
        for (size_t i = first; i < m->patches.size(); ++i)
        {
            m->patches[i].program = m->openPrograms;
            for (unsigned k = 0; k < m->layersOn; ++k)
                Impl::putIn(m->layers[k].data.data(), m->patches[i], m->values[k].data());
        }
    }
    m->vu1.execute(m->memory.getVU1Code(), PS2_VU1_CODE_SIZE, m->memory.getVU1Data(), PS2_VU1_DATA_SIZE, m->gs, &m->memory,
                   startPC, top, itop, 65536);
    for (unsigned k = 0; k < m->layersOn; ++k)
        m->layers[k].vu1->execute(m->memory.getVU1Code(), PS2_VU1_CODE_SIZE, m->layers[k].data.data(), PS2_VU1_DATA_SIZE, m->gs,
                                  &m->memory, startPC, top, itop, 65536);
}

void Vif1Parallel::wrote(uint32_t address, uint32_t count, uint32_t cl, uint32_t wl)
{
    if (m->layersOn == 0u)
        return;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t at = (address + (cl > wl ? i / wl * cl + i % wl : i)) & 0x3FFu;
        m->written[at / 64u] |= 1ull << (at % 64u);
    }
}

void Vif1Parallel::setInBetween(unsigned count, const float *fractions, double vblanks, uint64_t tick)
{
    m->vblanks = vblanks;
    m->tick = tick;
    m->layersWanted = std::min(count, Vif1InBetween::kMaxPictures);
    for (unsigned k = 0; k < m->layersWanted; ++k)
        m->fractions[k] = fractions[k];
}

unsigned Vif1Parallel::inBetweenPictures() const
{
    return m->layersOn;
}

bool Vif1Parallel::inBetweenUsable() const
{
    return m->usable;
}

const Vif1InBetween::Stats &Vif1Parallel::inBetweenStats() const
{
    return m->inBetween.stats();
}

bool Vif1Parallel::run(const std::vector<Segment> &stream)
{
    // Not tracked unless it runs below: the picture after has no last one then.
    const unsigned layersBefore = std::exchange(m->layersOn, 0u);
    m->usable = false;
    if (layersBefore != 0u && (m->serialBatches != 0u || m->layersWanted == 0u || m->memory.vif1CommandPending()))
        m->inBetween.forget();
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
    m->layersOn = m->layersWanted;
    if (m->layersOn != 0u)
    {
        m->inBetween.begin(m->layersOn, m->fractions.data(), m->vblanks);
        m->written.fill(0u);
        for (unsigned k = 0; k < m->layersOn; ++k)
        {
            std::memcpy(m->layers[k].data.data(), m->memory.getVU1Data(), PS2_VU1_DATA_SIZE);
            m->layers[k].vu1->state() = m->vu1.state();
        }
    }
    m->openTask();
    for (size_t i = 0; i < stream.size(); ++i)
    {
        m->transfer = &stream[i];
        m->streamEnd = stream.data() + stream.size();
        m->segmentStart = m->transferBegin = stream[i].data;
        m->transferEnd = stream[i].data + stream[i].size;
        m->memory.processVIF1Data(stream[i].data, stream[i].size);
        const uint32_t left = static_cast<uint32_t>(stream[i].data + stream[i].size - m->segmentStart);
        if (left != 0u)
            m->open->segments.push_back({m->segmentStart, left});
    }
    m->closeTask();
    if (m->layersOn != 0u)
        m->usable = m->inBetween.finish();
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
