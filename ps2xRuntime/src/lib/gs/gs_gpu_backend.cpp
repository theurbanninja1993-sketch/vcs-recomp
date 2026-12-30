#include <cstring>
#include "ThreadNaming.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/gs_thread_sampler.h"
#if defined(__linux__)
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

// The GPU worker's thread id and CPU clock, for PS2X_PC_SAMPLE_GPU (LCS).
std::atomic<int> g_ps2GsGpuWorkerTid{0}, g_ps2GsGpuWorkerClock{0};

#include "runtime/gs/gpu/gs_gpu_renderer.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <future>
#include <iostream>
#include <utility>

// The window's GL context (raylib's, via GLFW) so the renderer can join its
// share group and hand the composed display texture straight to the host.
#if defined(__linux__) && !defined(PS2X_IS_ANDROID)
#define GLFW_EXPOSE_NATIVE_X11
#define GLFW_EXPOSE_NATIVE_GLX
#include <GLFW/glfw3.h>
#include <GLFW/glfw3native.h>
#elif defined(_WIN32)
#define GLFW_EXPOSE_NATIVE_WIN32
#define GLFW_EXPOSE_NATIVE_WGL
#include <GLFW/glfw3.h>
#include <GLFW/glfw3native.h>
#endif

#include "runtime/gs/gpu/gl_context.h"

namespace gsgpu
{
    // Called on the host (main) thread once the window exists and its context
    // is current. Safe to call again on a resize/recreate.
    void publishHostGlContext()
    {
#if defined(__linux__) && !defined(PS2X_IS_ANDROID)
        GLFWwindow *window = glfwGetCurrentContext();
        if (window == nullptr)
            return;
        g_hostSharedGlContext.store(reinterpret_cast<uintptr_t>(glfwGetGLXContext(window)), std::memory_order_relaxed);
        g_hostSharedGlDisplay.store(reinterpret_cast<uintptr_t>(glfwGetX11Display()), std::memory_order_relaxed);
#elif defined(_WIN32)
        GLFWwindow *window = glfwGetCurrentContext();
        if (window == nullptr)
            return;
        g_hostSharedGlContext.store(reinterpret_cast<uintptr_t>(glfwGetWGLContext(window)), std::memory_order_relaxed);
        // The window's DC, so the renderer can create its context on the same
        // DC as raylib's. WGL shares reliably only between contexts with
        // compatible pixel formats, and a private window picks its own.
        HWND hwnd = glfwGetWin32Window(window);
        HDC dc = hwnd ? GetDC(hwnd) : nullptr;
        g_hostSharedGlDisplay.store(reinterpret_cast<uintptr_t>(dc), std::memory_order_relaxed);
        // The renderer's context, made here while the host's is current on this
        // thread (see g_hostPreparedGlContext). Once: the render thread keeps it.
        static bool s_prepared = false;
        HGLRC host = glfwGetWGLContext(window);
        if (!s_prepared && dc != nullptr && host != nullptr && std::getenv("PS2X_GL_NO_PREPARED") == nullptr)
        {
            s_prepared = true;
            using CreateContextAttribsFn = HGLRC(WINAPI *)(HDC, HGLRC, const int *);
            auto createContextAttribs =
                reinterpret_cast<CreateContextAttribsFn>(wglGetProcAddress("wglCreateContextAttribsARB"));
            for (int minor = 6; minor >= 5 && createContextAttribs != nullptr; --minor)
            {
                const int attributes[] = {0x2091 /* WGL_CONTEXT_MAJOR_VERSION_ARB */, 4,
                                          0x2092 /* WGL_CONTEXT_MINOR_VERSION_ARB */, minor,
                                          0x9126 /* WGL_CONTEXT_PROFILE_MASK_ARB */, 1 /* core */, 0};
                if (HGLRC context = createContextAttribs(dc, host, attributes))
                {
                    g_hostPreparedGlContext.store(reinterpret_cast<uintptr_t>(context), std::memory_order_relaxed);
                    break;
                }
                std::fprintf(stderr, "[gs:gpu] host thread: shared 4.%d core refused (Windows error %lu)\n", minor,
                             static_cast<unsigned long>(GetLastError()));
            }
        }
#else
        (void)0;
#endif
    }
}

namespace
{
    // Bounds on what is queued. Short (a frame is ~60k primitives): with a long
    // backlog every vertex had left the CPU caches again when it was drawn, and
    // a GPU thread that fell behind stayed behind (see waitForVif1BundleSpace).
    // A SubmitRun counts as one command, so its vertices have their own bound.
    // The GS frontend waits at these bounds between packets (WaitForSpace), others
    // and a long packet at kHardBound times as much: that wait is with the GS's
    // locks held, and at a VBlank the game thread waited behind it.
    constexpr size_t kMaxQueuedCommands = 8192u;
    constexpr size_t kMaxQueuedVertices = 1u << 16;
    constexpr size_t kHardBound = 4u;
    // With geometry pairing each primitive is a command of its own.
    constexpr size_t kMaxPairedCommands = 65536u;
}

GSGpuBackend::GSGpuBackend() : GSGpuBackend(nullptr) {}

GSGpuBackend::GSGpuBackend(std::unique_ptr<GSRasterBackend> other) : m_other(std::move(other))
{
    if (!m_other)
    {
        const char *env = std::getenv("PS2X_INTERP_GEOM");
        m_pairing = env != nullptr && std::atoi(env) == 1;
    }
    m_thread = std::thread([this]()
                           { renderLoop(); });
    if (m_pairing)
    {
        m_pairer = std::make_unique<gsgpu::GeomPairer>();
        m_pairThread = std::thread([this]()
                                   { pairLoop(); });
    }
}

GSGpuBackend::~GSGpuBackend()
{
    Flush();
    if (m_pairThread.joinable())
    {
        {
            std::lock_guard<std::mutex> lock(m_pairMutex);
            m_pairStop = true;
        }
        m_pairWork.notify_all();
        m_pairThread.join();
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
    }
    m_workAvailable.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}

namespace
{
    // Hand-over sizes. Each hand-over to an idle render thread is a futex wake
    // on this side and a sleep on the other (3-5% of each thread at 128 / 768);
    // a frame is ~60k primitives, so these batches are still ~1/60 of one.
    constexpr size_t kBatchCommands = 512u;
    constexpr uint32_t kRunVertices = 3072u;
}

void GSGpuBackend::enqueue(Command &&command, bool urgent)
{
    std::lock_guard<Ps2LightMutex> pendingLock(m_pendingMutex);
    enqueueLocked(std::move(command), urgent);
}

// The renderer knows a texture sent again by its hash (Renderer::uploadImage).
// Hashed here, once its last piece is in: thousands a frame, and the render
// thread, which has the most to do, then does not read the repeats at all.
void GSGpuBackend::finishUploadLocked()
{
    if (m_pending.empty())
        return;
    Command &last = m_pending.back();
    if (last.uploadBytes != 0u && last.uploadHash == 0u)
        last.uploadHash = XXH3_64bits(last.upload(), last.uploadBytes);
}

void GSGpuBackend::enqueueLocked(Command &&command, bool urgent)
{
    finishUploadLocked();
    m_pending.push_back(std::move(command));
    if (!urgent && m_pending.size() < kBatchCommands)
        return;
    flushPendingLocked(urgent);
}

GSGpuBackend::Command GSGpuBackend::makeLocked(CommandType type)
{
    Command command;
    command.type = type;
    command.payload = takePayloadLocked();
    return command;
}

std::unique_ptr<GSGpuBackend::Payload> GSGpuBackend::takePayloadLocked()
{
    if (m_freePayloads.empty())
        return std::make_unique<Payload>();
    std::unique_ptr<Payload> payload = std::move(m_freePayloads.back());
    m_freePayloads.pop_back();
    m_freePayloadsApprox.store(m_freePayloads.size(), std::memory_order_relaxed);
    return payload;
}

// What the render thread is done with comes back for reuse.
void GSGpuBackend::takeSpentLocked()
{
    if (m_freePayloads.empty())
        m_freePayloads.swap(m_spentPayloads);
    else if (!m_spentPayloads.empty())
    {
        for (auto &payload : m_spentPayloads)
            m_freePayloads.push_back(std::move(payload));
        m_spentPayloads.clear();
    }
    m_freePayloadsApprox.store(m_freePayloads.size(), std::memory_order_relaxed);
    constexpr size_t kMaxSpareChunks = 32u;
    for (auto &chunk : m_spentChunks)
        if (m_freeChunks.size() < kMaxSpareChunks)
            m_freeChunks.push_back(std::move(chunk));
    m_spentChunks.clear();
}

void GSGpuBackend::flushPendingLocked(bool urgent)
{
    finishUploadLocked();
    if (m_pairing)
    {
        // Through the pairing thread (it hands the batch on to the render
        // queue). Spent payloads come back here as on the direct path.
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            takeSpentLocked();
        }
        bool wasEmpty = false;
        {
            std::unique_lock<std::mutex> lock(m_pairMutex);
            m_pairSpace.wait(lock, [this]()
                             { return m_pairIn.size() < kMaxPairedCommands; });
            wasEmpty = m_pairIn.empty();
            if (wasEmpty)
                m_pairIn.swap(m_pending);
            else
                for (Command &pending : m_pending)
                    m_pairIn.push_back(std::move(pending));
            m_pending.clear();
        }
        if (wasEmpty)
            m_pairWork.notify_one();
        return;
    }
    bool wake = false;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_space.wait(lock, [this]()
                     { return !queueFullLocked(kHardBound); });
        takeSpentLocked();
        if (m_queue.empty())
        {
            m_queue.swap(m_pending);
            m_queueVertices.swap(m_pendingVertices); // empty with the queue
            m_queueIndices.swap(m_pendingIndices);
        }
        else
        {
            // Runs index the vertex stream they arrived with: rebase them.
            const uint32_t base = static_cast<uint32_t>(m_queueVertices.size());
            const uint32_t indexBase = static_cast<uint32_t>(m_queueIndices.size());
            for (Command &pending : m_pending)
            {
                if (pending.type == CommandType::SubmitRun || pending.type == CommandType::SubmitIndexed)
                {
                    pending.run.begin += base;
                    pending.run.indexBegin += indexBase;
                }
                m_queue.push_back(std::move(pending));
            }
            m_queueVertices.insert(m_queueVertices.end(), m_pendingVertices.begin(), m_pendingVertices.end());
            m_queueIndices.insert(m_queueIndices.end(), m_pendingIndices.begin(), m_pendingIndices.end());
        }
        m_pending.clear();
        m_pendingVertices.clear();
        m_pendingIndices.clear();
        if (queueFullLocked(1u))
            m_queueFull.store(true, std::memory_order_relaxed);
        m_urgent = m_urgent || urgent;
        // A wake-up is a system call here and a sleep there, and the render
        // thread is through a batch before the next one comes: woken for some
        // work at once, or for what somebody waits for. It also looks by itself
        // after a millisecond, and with nothing there sleeps until there is.
        wake = m_renderWait == RenderWait::ForAnything ||
               (m_renderWait == RenderWait::Briefly &&
                (urgent || m_queue.size() >= 4u * kBatchCommands || m_queueVertices.size() >= 4u * kRunVertices));
    }
    if (wake)
        m_workAvailable.notify_one();
}

bool GSGpuBackend::queueFullLocked(size_t times) const
{
    return m_queue.size() >= times * kMaxQueuedCommands || m_queueVertices.size() >= times * kMaxQueuedVertices ||
           m_queueIndices.size() >= times * kMaxQueuedVertices;
}

void GSGpuBackend::WaitForSpace()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_space.wait(lock, [this]()
                 { return !m_queueFull.load(std::memory_order_relaxed); });
}

void GSGpuBackend::toRenderQueue(std::vector<Command> &batch)
{
    bool wasEmpty = false;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_space.wait(lock, [this]()
                     { return m_queue.size() < kMaxPairedCommands; });
        wasEmpty = m_queue.empty();
        if (wasEmpty)
            m_queue.swap(batch);
        else
            for (Command &command : batch)
                m_queue.push_back(std::move(command));
        batch.clear();
    }
    if (wasEmpty)
        m_workAvailable.notify_one();
}

void GSGpuBackend::pairLoop()
{
    ThreadNaming::SetCurrentThreadName("GsGeomPair");
    std::vector<Command> batch;
    GSDrawState state{};
    bool stateChanged = true;
    for (;;)
    {
        {
            std::unique_lock<std::mutex> lock(m_pairMutex);
            m_pairWork.wait(lock, [this]()
                            { return m_pairStop || !m_pairIn.empty(); });
            if (m_pairIn.empty() && m_pairStop)
                break;
            batch.swap(m_pairIn);
        }
        m_pairSpace.notify_all();
        const bool on = g_gsFrameInterp.load(std::memory_order_relaxed);
        for (Command &command : batch)
        {
            if (command.type == CommandType::State)
            {
                state = command.payload->state;
                stateChanged = true;
            }
            else if (command.type == CommandType::Submit && on)
            {
                // Always set: unpaired primitives get their own positions, so
                // the shadow batch stays the same size as the real one.
                m_pairer->pair(state, command.paired->vertices.data(), command.vertexCount, stateChanged,
                               command.paired->blended.data());
                command.hasBlend = true;
                stateChanged = false;
            }
        }
        toRenderQueue(batch);
    }
}

void GSGpuBackend::runSync(const std::function<void()> &fn, const char *why) const
{
    // PS2X_SYNC_STATS=1: time callers spend waiting for the render thread.
    static const bool s_stats = std::getenv("PS2X_SYNC_STATS") != nullptr;
    struct Timer
    {
        const char *why;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~Timer()
        {
            static std::mutex s_mutex;
            static std::map<std::string, std::pair<uint64_t, double>> s_sites;
            static uint64_t s_calls = 0;
            std::lock_guard<std::mutex> lock(s_mutex);
            auto &site = s_sites[why];
            ++site.first;
            site.second += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (++s_calls % 5000u == 0u || s_calls == 1u) // the first one creates the file
            {
                // Written to sync.log next to the executable as well as stderr:
                // the Windows build has no console, so stderr alone means these
                // numbers are never actually seen there.
                static FILE *s_file = std::fopen("sync.log", "a");
                char line[1024];
                int written = std::snprintf(line, sizeof(line), "[sync:gs]");
                for (auto &[name, entry] : s_sites)
                {
                    if (written < 0 || static_cast<size_t>(written) >= sizeof(line))
                        break;
                    written += std::snprintf(line + written, sizeof(line) - static_cast<size_t>(written),
                                             " %s=%llu/%dms", name.c_str(),
                                             static_cast<unsigned long long>(entry.first),
                                             static_cast<int>(entry.second * 1000.0));
                }
                if (written > 0 && static_cast<size_t>(written) < sizeof(line) - 1)
                    line[written++] = '\n';
                line[written < 0 ? 0 : (static_cast<size_t>(written) < sizeof(line) ? written : sizeof(line) - 1)] = '\0';
                if (s_file != nullptr)
                {
                    std::fputs(line, s_file);
                    std::fflush(s_file);
                }
                std::fputs(line, stderr);
                s_sites.clear();
            }
        }
    };
    std::optional<Timer> timer;
    if (s_stats)
        timer.emplace(Timer{why});
    std::promise<void> done;
    Command command = Command::make(CommandType::Call);
    command.payload->call = [&]()
    {
        fn();
        done.set_value();
    };
    const_cast<GSGpuBackend *>(this)->enqueue(std::move(command), true);
    done.get_future().wait();
}

void GSGpuBackend::renderLoop()
{
    ThreadNaming::SetCurrentThreadName("GsGpu");
    ps2StartThreadSampler("GsGpu"); // PS2X_GSGPU_SAMPLE (Windows)
#if defined(__linux__)
    clockid_t cpuClock{};
    if (pthread_getcpuclockid(pthread_self(), &cpuClock) == 0)
    {
        g_ps2GsGpuWorkerClock.store(static_cast<int>(cpuClock));
        g_ps2GsGpuWorkerTid.store(static_cast<int>(syscall(SYS_gettid)));
    }
#endif
    std::vector<Command> batch;
    std::vector<GSVertex> batchVertices;
    std::vector<uint16_t> batchIndices;
    std::vector<std::unique_ptr<Payload>> spent;
    for (;;)
    {
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            for (auto &payload : spent)
            {
                for (auto &chunk : payload->chunks)
                    m_spentChunks.push_back(std::move(chunk));
                payload->chunks.clear();
            }
            // Back to the producer for reuse (see makeLocked). Not capped: a cap
            // freed the excess here, and a heavy frame (thousands of uploads, CLUT
            // loads and state changes) was back to a malloc on one thread for a
            // free on the other. They are bounded by what is in flight anyway.
            {
                const Ps2SamplerPhase recyclePhase{"recycle"};
                // Capped: past this many waiting for reuse the rest are
                // freed (the pool otherwise only grew - one per command ever
                // in flight at once, never shrinking).
                constexpr size_t kMaxSpare = 16384;
                for (auto &payload : spent)
                    if (m_spentPayloads.size() + m_freePayloadsApprox.load(std::memory_order_relaxed) < kMaxSpare)
                        m_spentPayloads.push_back(std::move(payload));
                spent.clear(); // the rest are freed here
            }
            const auto ready = [this]()
            { return m_stop || !m_queue.empty(); };
            if (!ready())
            {
                m_renderWait = RenderWait::Briefly;
                // PS2X_GS_RENDER_NAP=<ms>: longer, for fewer and larger portions
                // of work to the driver (a test, see driverWithoutThreads).
                static const int s_nap = []()
                {
                    const char *env = std::getenv("PS2X_GS_RENDER_NAP");
                    return env != nullptr ? std::clamp(std::atoi(env), 1, 16) : 1;
                }();
                if (s_nap > 1)
                    m_workAvailable.wait_for(lock, std::chrono::milliseconds(s_nap), [this]()
                                             { return m_stop || m_urgent || m_queueFull.load(std::memory_order_relaxed); });
                if (!m_workAvailable.wait_for(lock, std::chrono::milliseconds(1), ready))
                {
                    m_renderWait = RenderWait::ForAnything;
                    m_workAvailable.wait(lock, ready);
                }
                m_renderWait = RenderWait::No;
            }
            if (m_queue.empty() && m_stop)
                break;
            batch.swap(m_queue);
            batchVertices.swap(m_queueVertices);
            batchIndices.swap(m_queueIndices);
            m_queueFull.store(false, std::memory_order_relaxed);
            m_urgent = false;
        }
        if (batch.size() >= kMaxQueuedCommands || batchVertices.size() >= kMaxQueuedVertices ||
            batchIndices.size() >= kMaxQueuedVertices)
            m_space.notify_all(); // a producer may be waiting for room
        m_execVertices = batchVertices.data();
        m_execIndices = batchIndices.data();
        const Ps2SamplerPhase dispatchPhase{"dispatch"};
        for (Command &command : batch)
        {
            execute(command);
            if (Payload *payload = command.payload.get())
            {
                payload->call = nullptr;
                // Recycled payloads keep a small buffer for the next upload; a
                // big one is given back (it was the LCS leak: every payload
                // kept its last image, up to 256 KB, forever).
                if (payload->data.capacity() > (32u << 10))
                    std::vector<uint8_t>().swap(payload->data);
                else
                    payload->data.clear();
                spent.push_back(std::move(command.payload));
            }
        }
        batch.clear();
        batchVertices.clear();
        batchIndices.clear();
        m_execVertices = nullptr;
        m_execIndices = nullptr;
    }
    m_hostRenderer.store(nullptr);
    m_renderer.reset(); // GL objects die with the context, on this thread
    m_other.reset();
}

void GSGpuBackend::executeOther(Command &command)
{
    switch (command.type)
    {
    case CommandType::State:
        m_currentState = command.payload->state;
        m_stateChanged = true;
        break;
    case CommandType::SubmitRun:
        if (command.vertexCount != 0u && command.run.vertices != 0u)
            m_other->SubmitDrawRun(m_currentState, command.vertexCount, m_execVertices + command.run.begin,
                                   command.run.vertices / command.vertexCount, m_stateChanged);
        m_stateChanged = false;
        break;
    case CommandType::SubmitIndexed:
        m_other->SubmitIndexedTriangles(m_currentState, m_execVertices + command.run.begin, command.run.vertices,
                                        m_execIndices + command.run.indexBegin, command.run.indices / 3u, m_stateChanged);
        m_stateChanged = false;
        break;
    case CommandType::LoadClut:
        m_other->LoadClut(command.clut.tex0, command.clut.texclut);
        break;
    case CommandType::BeginTransfer:
        m_other->BeginTransfer(command.transfer);
        break;
    case CommandType::TransferImage:
        m_other->TransferImage(command.transfer, command.upload(), command.uploadBytes, command.uploadHash);
        break;
    case CommandType::UploadImage:
        m_other->UploadImage(command.upload(), command.uploadBytes);
        break;
    case CommandType::TextureFlush:
        m_other->TextureFlush();
        break;
    case CommandType::Call:
        command.payload->call();
        break;
    case CommandType::Submit: // the pairing and the pictures in between are the OpenGL renderer's
    case CommandType::SetLayers:
    case CommandType::ReleaseChunks:
        break;
    }
}

void GSGpuBackend::execute(Command &command)
{
    if (m_other)
    {
        executeOther(command);
        return;
    }
    // Created on the first command rather than when the thread starts. The
    // Renderer's constructor creates its GL context, and that context can only
    // join the window's share group if the window exists and its context has
    // been published. This thread is started by the GS constructor, which runs
    // long before the window, so deferring it here means the first command -
    // the GS init, itself now ordered after the window - brings it up.
    if (!m_renderer)
    {
        m_renderer = std::make_unique<gsgpu::Renderer>();
        m_hostRenderer.store(m_renderer.get());
    }
    switch (command.type)
    {
    case CommandType::State:
        m_currentState = command.payload->state;
        m_stateChanged = true;
        break;
    case CommandType::Submit:
        // By reference: a primitive used to copy the whole draw state.
        m_renderer->submitPrimitive(m_currentState, command.paired->vertices.data(), command.vertexCount, m_stateChanged,
                                    command.hasBlend ? command.paired->blended.data() : nullptr);
        m_stateChanged = false;
        break;
    case CommandType::SubmitRun:
        if (command.vertexCount != 0u && command.run.vertices != 0u)
            m_renderer->submitPrimitives(m_currentState, m_execVertices + command.run.begin, command.vertexCount,
                                         command.run.vertices / command.vertexCount, m_stateChanged, command.layer);
        m_stateChanged = false;
        break;
    case CommandType::SubmitIndexed:
        m_renderer->submitIndexed(m_currentState, m_execVertices + command.run.begin, command.run.vertices,
                                  m_execIndices + command.run.indexBegin, command.run.indices, m_stateChanged, command.layer);
        m_stateChanged = false;
        break;
    case CommandType::LoadClut:
        m_renderer->loadClut(command.clut.tex0, command.clut.texclut);
        break;
    case CommandType::BeginTransfer:
        m_renderer->beginTransfer(command.transfer);
        break;
    case CommandType::TransferImage:
        m_renderer->transferImage(command.transfer, command.upload(), command.uploadBytes, command.uploadHash);
        break;
    case CommandType::UploadImage:
        m_renderer->uploadImage(command.upload(), command.uploadBytes, command.uploadHash);
        break;
    case CommandType::SetLayers:
        m_renderer->setLayers(command.layer, command.layers);
        break;
    case CommandType::ReleaseChunks: // renderLoop hands them back
        break;
    case CommandType::TextureFlush:
        m_renderer->textureFlush();
        break;
    case CommandType::Call:
        command.payload->call();
        break;
    }
}

void GSGpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    runSync([&]()
            { m_other ? m_other->Initialize(vram, vramSize) : m_renderer->initialize(vram, vramSize); });
}

void GSGpuBackend::Reset()
{
    runSync([&]()
            { m_other ? m_other->Reset() : m_renderer->reset(); });
}

void GSGpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    SubmitDraw(batch, true);
}

void GSGpuBackend::SubmitDraw(const GSPrimitiveBatch &batch, bool stateChanged)
{
    std::lock_guard<Ps2LightMutex> lock(m_pendingMutex);
    finishUploadLocked();
    // Member-wise: a memcmp also compared GSDrawState's padding, which the Windows
    // build leaves undefined, so nearly every primitive looked like a state change
    // (a State command, a 177-byte copy and a new draw key per primitive).
    // Not at all when the frontend says nothing changed since the last one.
    if ((stateChanged || !m_haveLastState) && (!m_haveLastState || !(m_lastState == batch.state)))
    {
        Command state = makeLocked(CommandType::State);
        state.payload->state = batch.state;
        m_pending.push_back(std::move(state));
        m_lastState = batch.state;
        m_haveLastState = true;
    }
    if (m_pairing)
    {
        // The pairing thread matches primitives one command each.
        Command &command = m_pending.emplace_back();
        command.type = CommandType::Submit;
        command.vertexCount = batch.vertexCount;
        command.paired = std::make_unique<PairedPrimitive>();
        command.paired->vertices = batch.vertices;
        if (m_pending.size() >= kBatchCommands)
            flushPendingLocked();
        return;
    }
    // Primitives with one state go as one command: LCS draws ~60k a frame,
    // and a command each (with its queue moves and dispatch) was most of the
    // frontend's and a good part of the render thread's per-primitive cost.
    // Their vertices go into one stream beside the commands. The pending batch
    // is handed over every kRunVertices vertices, so the render thread is not
    // left waiting behind a long run.
    Command *run = nullptr;
    if (!m_pending.empty())
    {
        Command &back = m_pending.back();
        if (back.type == CommandType::SubmitRun && back.vertexCount == batch.vertexCount && back.layer == m_submitLayer)
            run = &back;
    }
    if (run == nullptr)
    {
        run = &m_pending.emplace_back();
        run->type = CommandType::SubmitRun;
        run->vertexCount = batch.vertexCount;
        run->layer = m_submitLayer;
        run->run.begin = static_cast<uint32_t>(m_pendingVertices.size());
    }
    // One at a time, not a range insert (a libc memmove call per primitive), and
    // with gsCopyVertex: the batch was written that way just before.
    for (uint8_t i = 0; i < batch.vertexCount; ++i)
        gsCopyVertex(m_pendingVertices.emplace_back(), batch.vertices[i]);
    run->run.vertices += batch.vertexCount;
    if (m_pendingVertices.size() >= kRunVertices || m_pending.size() >= kBatchCommands)
        flushPendingLocked();
}

void GSGpuBackend::SubmitDrawRun(const GSDrawState &state, uint8_t vertexCount, const GSVertex *vertices,
                                 uint32_t primitiveCount, bool stateChanged)
{
    if (primitiveCount == 0u)
        return;
    if (m_pairing || vertexCount == 0u || vertexCount > 3u)
    {
        GSRasterBackend::SubmitDrawRun(state, vertexCount, vertices, primitiveCount, stateChanged);
        return;
    }
    // SubmitDraw for a whole run under one lock: one state check, one run
    // command and one copy of the vertices (the frontend's per-primitive calls
    // were ~20% of its thread in lock, unlock and per-call work).
    std::lock_guard<Ps2LightMutex> lock(m_pendingMutex);
    finishUploadLocked();
    if ((stateChanged || !m_haveLastState) && (!m_haveLastState || !(m_lastState == state)))
    {
        Command stateCommand = makeLocked(CommandType::State);
        stateCommand.payload->state = state;
        m_pending.push_back(std::move(stateCommand));
        m_lastState = state;
        m_haveLastState = true;
    }
    Command *run = nullptr;
    if (!m_pending.empty())
    {
        Command &back = m_pending.back();
        if (back.type == CommandType::SubmitRun && back.vertexCount == vertexCount && back.layer == m_submitLayer)
            run = &back;
    }
    if (run == nullptr)
    {
        run = &m_pending.emplace_back();
        run->type = CommandType::SubmitRun;
        run->vertexCount = vertexCount;
        run->layer = m_submitLayer;
        run->run.begin = static_cast<uint32_t>(m_pendingVertices.size());
    }
    const uint32_t count = static_cast<uint32_t>(vertexCount) * primitiveCount;
    m_pendingVertices.insert(m_pendingVertices.end(), vertices, vertices + count);
    run->run.vertices += count;
    if (m_pendingVertices.size() >= kRunVertices || m_pending.size() >= kBatchCommands)
        flushPendingLocked();
}

void GSGpuBackend::SubmitIndexedTriangles(const GSDrawState &state, const GSVertex *vertices, uint32_t vertexCount,
                                          const uint16_t *indices, uint32_t triangleCount, bool stateChanged)
{
    if (triangleCount == 0u)
        return;
    // Flat triangles take the colour of their own last corner: not shared.
    if (m_pairing || !state.prim.iip)
    {
        GSRasterBackend::SubmitIndexedTriangles(state, vertices, vertexCount, indices, triangleCount, stateChanged);
        return;
    }
    std::lock_guard<Ps2LightMutex> lock(m_pendingMutex);
    finishUploadLocked();
    if ((stateChanged || !m_haveLastState) && (!m_haveLastState || !(m_lastState == state)))
    {
        Command stateCommand = makeLocked(CommandType::State);
        stateCommand.payload->state = state;
        m_pending.push_back(std::move(stateCommand));
        m_lastState = state;
        m_haveLastState = true;
    }
    Command *run = m_pending.empty() ? nullptr : &m_pending.back();
    if (run == nullptr || run->type != CommandType::SubmitIndexed || run->layer != m_submitLayer)
    {
        run = &m_pending.emplace_back();
        run->type = CommandType::SubmitIndexed;
        run->layer = m_submitLayer;
        run->run.begin = static_cast<uint32_t>(m_pendingVertices.size());
        run->run.indexBegin = static_cast<uint32_t>(m_pendingIndices.size());
    }
    const size_t indexCount = static_cast<size_t>(triangleCount) * 3u, first = m_pendingIndices.size();
    m_pendingVertices.insert(m_pendingVertices.end(), vertices, vertices + vertexCount);
    m_pendingIndices.resize(first + indexCount);
    uint16_t *to = m_pendingIndices.data() + first;
    const uint16_t base = static_cast<uint16_t>(run->run.vertices); // a run is far below 65536 vertices (kRunVertices)
    for (size_t i = 0; i < indexCount; ++i)
        to[i] = static_cast<uint16_t>(indices[i] + base);
    run->run.vertices += vertexCount;
    run->run.indices += static_cast<uint32_t>(indexCount);
    if (m_pendingIndices.size() >= kRunVertices || m_pendingVertices.size() >= kRunVertices || m_pending.size() >= kBatchCommands)
        flushPendingLocked();
}

unsigned GSGpuBackend::MaxLayers() const
{
    return m_pairing || !g_gsGpuActive.load(std::memory_order_relaxed) ? 0u : gsgpu::Renderer::kMaxLayers;
}

void GSGpuBackend::SetLayers(unsigned count, const GSLayerTimes &times)
{
    Command command;
    command.type = CommandType::SetLayers;
    command.layer = static_cast<uint8_t>(count);
    command.layers = times;
    enqueue(std::move(command));
}

void GSGpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<Ps2LightMutex> pendingLock(m_pendingMutex);
    Command command;
    command.type = CommandType::LoadClut;
    command.clut = ClutLoad{tex0, texclut};
    enqueueLocked(std::move(command));
}

void GSGpuBackend::BeginTransfer(const GSTransferCommand &transfer)
{
    std::lock_guard<Ps2LightMutex> pendingLock(m_pendingMutex);
    // Not handed over by itself: the image that follows joins it (uploadLocked).
    finishUploadLocked();
    Command &command = m_pending.emplace_back();
    command.type = CommandType::BeginTransfer;
    command.transfer = transfer;
    if (transfer.direction != 0u && m_pending.size() >= kBatchCommands)
        flushPendingLocked();
}

const uint8_t *GSGpuBackend::keepLocked(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_chunks.empty() || kChunkBytes - m_chunkUsed < sizeBytes)
    {
        // A bound for images that come without EndStableImages (PATH3).
        constexpr size_t kMaxChunks = 16u;
        if (m_chunks.size() >= kMaxChunks)
            releaseChunksLocked();
        if (m_freeChunks.empty())
            m_chunks.emplace_back(new uint8_t[kChunkBytes]);
        else
        {
            m_chunks.push_back(std::move(m_freeChunks.back()));
            m_freeChunks.pop_back();
        }
        m_chunkUsed = 0u;
    }
    uint8_t *const kept = m_chunks.back().get() + m_chunkUsed;
    std::memcpy(kept, data, sizeBytes);
    m_chunkUsed = std::min(kChunkBytes, (m_chunkUsed + sizeBytes + 15u) & ~15u);
    return kept;
}

void GSGpuBackend::releaseChunksLocked()
{
    ++m_stablePeriod; // m_stableImages point into them
    if (m_chunks.empty())
        return;
    Command command = makeLocked(CommandType::ReleaseChunks);
    command.payload->chunks.swap(m_chunks);
    enqueueLocked(std::move(command));
}

void GSGpuBackend::uploadLocked(const uint8_t *kept, const uint8_t *data, uint32_t sizeBytes, uint64_t hash)
{
    // The frontend hands an image over one GIF packet at a time: LCS sent ~8000
    // pieces a frame, each paying for a command and the renderer's per-upload
    // work. A piece right after another of the same transfer (a new transfer
    // always has its BeginTransfer between them) joins it instead.
    if (!m_pending.empty() && m_pending.back().uploadBytes != 0u)
    {
        Command &last = m_pending.back();
        if (!last.payload)
        {
            last.payload = takePayloadLocked();
            last.payload->data.assign(last.uploadData, last.uploadData + last.uploadBytes);
            last.uploadData = nullptr;
        }
        last.payload->data.insert(last.payload->data.end(), data, data + sizeBytes);
        last.uploadBytes += sizeBytes;
        last.uploadHash = 0u;
        return;
    }
    Command alone;
    alone.type = CommandType::UploadImage;
    const bool joins = !m_pending.empty() && m_pending.back().type == CommandType::BeginTransfer &&
                       m_pending.back().transfer.direction == 0u;
    Command &command = joins ? m_pending.back() : alone;
    if (joins)
        command.type = CommandType::TransferImage;
    if (kept == nullptr)
    {
        command.payload = takePayloadLocked();
        command.payload->data.assign(data, data + sizeBytes);
    }
    command.uploadData = kept;
    command.uploadBytes = sizeBytes;
    command.uploadHash = hash;
    if (!joins)
        m_pending.push_back(std::move(alone));
    // An image may go on with the next packet: handed over with what follows
    // it, unless a lot waits already.
    if (m_pending.size() >= kBatchCommands)
        flushPendingLocked();
}

void GSGpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return; // an IMAGE tag whose data comes in the next packet
    std::lock_guard<Ps2LightMutex> pendingLock(m_pendingMutex);
    const bool joins = !m_pending.empty() && m_pending.back().uploadBytes != 0u;
    const uint8_t *const kept = !joins && sizeBytes <= kChunkBytes ? keepLocked(data, sizeBytes) : nullptr;
    uploadLocked(kept, data, sizeBytes, 0u);
}

void GSGpuBackend::UploadStableImage(const uint8_t *data, uint32_t sizeBytes)
{
    // Below, a copy costs no more than the lookup, and a repeat is likely a copy
    // of its own anyway (PS2Memory::writeIORegister shares bigger blocks only).
    constexpr uint32_t kMinShared = 512u;
    if (sizeBytes < kMinShared || sizeBytes > kChunkBytes)
    {
        UploadImage(data, sizeBytes);
        return;
    }
    std::lock_guard<Ps2LightMutex> pendingLock(m_pendingMutex);
    constexpr size_t kSlots = 8192u;
    if (m_stableImages.empty())
        m_stableImages.resize(kSlots);
    const uint64_t mixed = (reinterpret_cast<uintptr_t>(data) >> 4) * 0x9E3779B97F4A7C15ull;
    StableImage &slot = m_stableImages[(mixed >> 32) % kSlots];
    if (slot.period != m_stablePeriod || slot.data != data || slot.bytes != sizeBytes)
    {
        const uint8_t *const kept = keepLocked(data, sizeBytes); // may start a new period
        slot = StableImage{data, kept, XXH3_64bits(kept, sizeBytes), sizeBytes, m_stablePeriod};
    }
    uploadLocked(slot.kept, data, sizeBytes, slot.hash);
}

void GSGpuBackend::EndStableImages()
{
    std::lock_guard<Ps2LightMutex> pendingLock(m_pendingMutex);
    releaseChunksLocked();
}

void GSGpuBackend::Flush()
{
    Command command = Command::make(CommandType::Call);
    command.payload->call = []() {};
    enqueue(std::move(command), true);
}

void GSGpuBackend::TextureFlush()
{
    Command command;
    command.type = CommandType::TextureFlush;
    enqueue(std::move(command));
}

void GSGpuBackend::Sync(GSSyncReason reason)
{
    // FINISH/presentation are ordered in the stream; other reasons need the
    // render thread (and local memory) to be up to date.
    if (reason == GSSyncReason::Finish || reason == GSSyncReason::Presentation)
        return;
    runSync([&]()
            { m_other ? m_other->Sync(reason) : m_renderer->syncLocalMemory(); }, "sync");
}

PresentationFrame GSGpuBackend::Present(const GSPresentationRequest &request)
{
    static const bool s_sync = std::getenv("PS2X_GS_GPU_SYNC_PRESENT") != nullptr;
    if (!s_sync)
    {
        // The guest never waits for presentation: queue it and hand back the
        // newest finished frame (at most one VBlank old).
        Command command = Command::make(CommandType::Call);
        command.payload->call = [this, request]()
        {
            PresentationFrame frame = m_other ? m_other->Present(request) : m_renderer->present(request);
            if (frame.unchanged)
                return; // nothing finished yet: a later poll collects it
            std::lock_guard<std::mutex> lock(m_frameMutex);
            m_lastFrame = std::move(frame);
            ++m_lastFrameSeq;
        };
        enqueue(std::move(command), true);
        // Each finished frame is handed over once, by move: copying it here
        // (megabytes at a high internal scale) cost the game thread - which
        // calls this every VBlank - milliseconds per frame on a slow CPU.
        std::lock_guard<std::mutex> lock(m_frameMutex);
        if (m_lastHandedSeq == m_lastFrameSeq)
        {
            PresentationFrame none;
            none.unchanged = true;
            return none;
        }
        m_lastHandedSeq = m_lastFrameSeq;
        return std::move(m_lastFrame);
    }
    PresentationFrame frame;
    runSync([&]()
            { frame = m_other ? m_other->Present(request) : m_renderer->present(request); }, "present");
    return frame;
}

bool GSGpuBackend::PollPresentation(PresentationFrame &out)
{
    static const bool s_sync = std::getenv("PS2X_GS_GPU_SYNC_PRESENT") != nullptr;
    if (s_sync)
        return false;
    // Collect a readback still in flight (the renderer hands each present the
    // copy made one present earlier, so the newest picture is waiting there
    // when the game repeats it), for the next VBlank to pick up.
    Command command = Command::make(CommandType::Call);
    command.payload->call = [this]()
    {
        PresentationFrame frame;
        if (!(m_other ? m_other->PollPresentation(frame) : m_renderer->collectPendingReadback(frame)))
            return;
        std::lock_guard<std::mutex> lock(m_frameMutex);
        m_lastFrame = std::move(frame);
        ++m_lastFrameSeq;
    };
    enqueue(std::move(command), true);
    // Hand over a frame finished since the caller last had one - the queued
    // present's own result included, which used to wait for the next new picture.
    std::lock_guard<std::mutex> lock(m_frameMutex);
    if (m_lastHandedSeq == m_lastFrameSeq || !m_lastFrame)
        return false;
    m_lastHandedSeq = m_lastFrameSeq;
    out = std::move(m_lastFrame);
    return true;
}

uint32_t GSGpuBackend::SynthesizeFrame(float phase, uint32_t &width, uint32_t &height)
{
    // Blocking, unlike Present: the caller needs the texture before it draws.
    // Same shape as ReadVram - enqueue an urgent command and wait for the render
    // thread to run it. The locals are captured by reference and the wait
    // guarantees they outlive the lambda.
    uint32_t texture = 0, w = 0, h = 0;
    std::promise<void> done;
    Command command = Command::make(CommandType::Call);
    command.payload->call = [&]()
    {
        texture = m_renderer ? m_renderer->synthesizeHostFrame(phase, w, h) : 0u;
        done.set_value();
    };
    enqueue(std::move(command), true);
    done.get_future().wait();
    width = w;
    height = h;
    return texture;
}

void GSGpuBackend::RequestSynthesis(double displayTime)
{
    if (m_pairing && g_gsFrameInterp.load(std::memory_order_relaxed))
    {
        // Lockstep: the host chooses for itself (LatestSynthesis).
        m_hostDisplayTime.store(displayTime, std::memory_order_relaxed);
        return;
    }
    if (m_synthInFlight.exchange(true))
        return; // the previous request is still queued: it will serve
    Command command = Command::make(CommandType::Call);
    command.payload->call = [this, displayTime]()
    {
        uint32_t w = 0, h = 0;
        const uint32_t texture = m_renderer ? m_renderer->synthesizeHostFrameAt(displayTime, w, h) : 0u;
        {
            std::lock_guard<std::mutex> lock(m_synthResultMutex);
            m_synthResultTexture = texture;
            m_synthResultWidth = w;
            m_synthResultHeight = h;
            ++m_synthResultSeq;
            // Swapped, not copied: the renderer ends up holding the buffer this one
            // had, and fills it again next round.
            m_synthResultPixelsValid = false;
            if (m_renderer != nullptr)
            {
                uint32_t pw = 0, ph = 0;
                bool pvalid = false;
                std::vector<uint8_t> &pixels = m_renderer->synthPixels(pw, ph, pvalid);
                if (pvalid && pw == w && ph == h)
                {
                    m_synthResultPixels.swap(pixels);
                    m_synthResultPixelsValid = true;
                }
            }
        }
        m_synthInFlight.store(false);
    };
    enqueue(std::move(command), true);
}

bool GSGpuBackend::LatestSynthesisPixels(std::vector<uint8_t> &pixels)
{
    std::lock_guard<std::mutex> lock(m_synthResultMutex);
    if (!m_synthResultPixelsValid)
    {
        pixels.clear();
        return false;
    }
    pixels = m_synthResultPixels; // the host uploads it straight away
    return true;
}

bool GSGpuBackend::LatestSynthesis(uint32_t &texture, uint32_t &width, uint32_t &height, uint64_t &seq)
{
    if (m_pairing && g_gsFrameInterp.load(std::memory_order_relaxed))
    {
        static const bool s_hostOff = std::getenv("PS2X_INTERP_GEOM_HOSTOFF") != nullptr; // test aid
        gsgpu::Renderer *renderer = m_hostRenderer.load();
        if (renderer == nullptr || s_hostOff ||
            !renderer->geomHostSelect(m_hostDisplayTime.load(std::memory_order_relaxed), texture, width, height))
            return false;
        seq = ++m_hostSelectSeq;
        return true;
    }
    std::lock_guard<std::mutex> lock(m_synthResultMutex);
    texture = m_synthResultTexture;
    width = m_synthResultWidth;
    height = m_synthResultHeight;
    seq = m_synthResultSeq;
    return m_synthResultSeq != 0;
}

bool GSGpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    bool cleared = false;
    runSync([&]()
            { cleared = m_other ? m_other->ClearFramebuffer(context, rgba) : m_renderer->clearFramebuffer(context, rgba); }, "clear");
    return cleared;
}

uint32_t GSGpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    uint32_t count = 0;
    runSync([&]()
            { count = m_other ? m_other->ConsumeLocalToHostBytes(dst, maxBytes) : m_renderer->consumeLocalToHostBytes(dst, maxBytes); }, "localToHost");
    return count;
}

uint32_t GSGpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    uint32_t value = 0;
    runSync([&]()
            { value = m_other ? m_other->ReadVram(psm, base, bw, x, y) : m_renderer->readVram(psm, base, bw, x, y); }, "readVram");
    return value;
}

void GSGpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    runSync([&]()
            { m_other ? m_other->WriteVram(psm, base, bw, x, y, value) : m_renderer->writeVram(psm, base, bw, x, y, value); }, "writeVram");
}

void GSGpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    runSync([&]()
            { m_other ? m_other->SnapshotVram(out) : m_renderer->snapshotVram(out); }, "snapshot");
}

GSTransferSnapshot GSGpuBackend::GetTransferSnapshot() const
{
    GSTransferSnapshot snapshot{};
    runSync([&]()
            { snapshot = m_other ? m_other->GetTransferSnapshot() : m_renderer->transferSnapshot(); }, "transferSnapshot");
    return snapshot;
}
