#include "runtime/gs/vk/vk_backend.h"

std::atomic<bool> g_gsVulkanActive{false};
char g_gsVulkanInfo[160] = {};

#if defined(PS2X_HAS_VULKAN)

#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/vk/vk_context.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/vk/vk_gs.h"
#include "runtime/gs/gs_texture_matcher.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <vector>

namespace gsvk
{
    namespace
    {
        constexpr uint32_t kLocalMemoryBytes = 4u * 1024u * 1024u;
        constexpr uint32_t kPageBytes = 8192u;
        constexpr uint32_t kMaxTargetHeight = 1024u;
        constexpr uint8_t PSM_CT32 = 0x00, PSM_CT24 = 0x01, PSM_CT16 = 0x02, PSM_CT16S = 0x0A;
        constexpr uint8_t PSM_T8 = 0x13, PSM_T4 = 0x14, PSM_T8H = 0x1B, PSM_T4HL = 0x24, PSM_T4HH = 0x2C;
        constexpr uint8_t PSM_Z16 = 0x32, PSM_Z16S = 0x3A;

        // The GL renderer's helpers (gs_gpu_renderer.cpp), unchanged.
        struct PageShape
        {
            uint32_t width, height;
        };

        PageShape pageShape(uint8_t psm)
        {
            switch (psm)
            {
            case PSM_CT16:
            case PSM_CT16S:
            case PSM_Z16:
            case PSM_Z16S:
                return {64u, 64u};
            case PSM_T8:
                return {128u, 64u};
            case PSM_T4:
                return {128u, 128u};
            default:
                return {64u, 32u};
            }
        }

        bool is16Bit(uint8_t psm)
        {
            return psm == PSM_CT16 || psm == PSM_CT16S || psm == PSM_Z16 || psm == PSM_Z16S;
        }

        uint32_t bitsPerPixel(uint8_t psm)
        {
            return static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(psm)));
        }

        // Byte range of a buffer: whole pages from the base page.
        void bufferRange(uint32_t block, uint32_t bw, uint32_t height, uint8_t psm, uint32_t &begin, uint32_t &end)
        {
            const PageShape shape = pageShape(psm);
            const uint32_t strideWidth = std::max<uint32_t>(bw, 1u) * 64u;
            const uint32_t pagesWide = (strideWidth + shape.width - 1u) / shape.width;
            const uint32_t pagesHigh = (std::max<uint32_t>(height, 1u) + shape.height - 1u) / shape.height;
            const uint32_t baseBytes = block * 256u;
            begin = baseBytes & ~(kPageBytes - 1u);
            const uint32_t misalign = (baseBytes & (kPageBytes - 1u)) != 0u ? kPageBytes : 0u;
            const uint64_t bytes = static_cast<uint64_t>(pagesWide) * pagesHigh * kPageBytes + misalign;
            end = static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(begin) + bytes, kLocalMemoryBytes));
        }

        // The draw state with what only shapes the vertices taken out: two
        // primitives with the same key draw in one batch (the vertices carry
        // the rest), as the GL renderer's DrawKey.
        GSDrawState batchKey(const GSDrawState &state)
        {
            GSDrawState key = state;
            key.prim.type = GS_PRIM_TRIANGLE;
            key.prim.iip = false;
            key.prim.fst = false;
            key.prim.aa1 = false;
            key.prim.ctxt = false;
            key.prim.fix = false;
            key.context.xyoffset = {};
            return key;
        }
    }

    class Backend final : public GSRasterBackend
    {
    public:
        Backend(std::unique_ptr<Context> vk, std::unique_ptr<GsGpu> gpu)
            : m_vk(std::move(vk)), m_gpu(std::move(gpu)),
              m_repl([this](const gsrepl::Image &image) { return m_gpu->createReplacement(image); },
                     [this](uint32_t id) { m_gpu->releaseReplacement(id); })
        {
            m_transferState.direction = 3u;
        }

        ~Backend() override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_checked != 0u)
                std::fprintf(stderr, "[gs:vk:check] %llu target checks\n", (unsigned long long)m_checked);
            m_gpu.reset(); // before the device goes
        }

        void Initialize(uint8_t *vram, uint32_t vramSize) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            m_vram = vram;
            m_cpu.Initialize(vram, vramSize);
            // Texture packs hash the CPU copy (kept current while a pack is
            // active: uploads and palette loads are mirrored into it).
            m_repl.setMemory(
                vram, [this](uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
                { return m_cpu.ReadVram(psm, bp, bw, x, y); }, &m_cpu.clutTable());
            if (m_vram)
                m_gpu->uploadVram(0u, std::min(vramSize, kLocalMemoryBytes), m_vram);
            m_mirrorStale = false;
        }

        void Reset() override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            flushBatch();
            m_cpu.Reset();
            m_currentClutSlot = 0u;
            m_clutNextSlot = 1u;
            m_clutCbp[0] = m_clutCbp[1] = 0u;
            m_transferState = {};
            m_transferState.direction = 3u;
            m_cpuTransfer = false;
            if (m_vram)
            {
                for (auto &target : m_targets)
                {
                    target->dirtyY0 = ~0u;
                    target->dirtyY1 = 0;
                }
                uploadFromMirror(0u, kLocalMemoryBytes);
            }
        }

        void Submit(const GSPrimitiveBatch &batch) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            submitPrimitive(batch.state, batch.vertices.data(), batch.vertexCount);
        }

        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            if (m_repl.active())
            {
                // The palette hash reads the CPU CLUT: drawn batches hash
                // with the palette they were drawn with.
                flushBatch();
                m_cpu.LoadClut(tex0, texclut);
                m_repl.clutLoaded();
            }
            loadClut(tex0, texclut);
        }

        void BeginTransfer(const GSTransferCommand &command) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            beginTransfer(command);
        }

        void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            uploadImage(data, sizeBytes);
        }

        void Flush() override {}
        void TextureFlush() override {}

        void Sync(GSSyncReason reason) override
        {
            // FINISH and presentation are ordered in the stream; the others
            // read local memory on the CPU.
            if (reason == GSSyncReason::Finish || reason == GSSyncReason::Presentation)
                return;
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            readbackVram();
        }

        PresentationFrame Present(const GSPresentationRequest &request) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            updateReplacements();
            const auto t0 = std::chrono::steady_clock::now();
            if (static const bool s_check = std::getenv("PS2X_VK_CHECK") != nullptr; s_check)
            {
                readbackVram();
                checkTargets();
            }
            // On the GPU at the internal resolution where the display reads
            // buffers the GPU drew; otherwise (movies, some cutscenes) from
            // local memory on the CPU, as the GL renderer does.
            PresentationFrame frame;
            m_composeWhy = "ok";
            const bool composed = composeOnGpu(request, frame);
            if (m_composeWhy != m_composeWhyReported)
            {
                // Which presentation path runs, when it changes: the CPU one
                // is native resolution whatever the setting.
                m_composeWhyReported = m_composeWhy;
                std::cerr << "[gs:vk] present: " << (composed ? "GPU compose" : "CPU compose (native resolution): ")
                          << (composed ? "" : m_composeWhy) << std::endl;
            }
            const auto t1 = std::chrono::steady_clock::now();
            if (!composed)
            {
                readbackVram();
                m_cpu.Sync(GSSyncReason::Presentation);
                m_cpu.TextureFlush();
                frame = m_cpu.Present(request);
            }
            const auto t2 = std::chrono::steady_clock::now();
            reportStats(std::chrono::duration<double, std::milli>(t1 - t0).count(),
                        std::chrono::duration<double, std::milli>(t2 - t1).count());
            applyScale();
            return frame;
        }

        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            readbackVram();
            const bool cleared = m_cpu.ClearFramebuffer(context, rgba);
            uploadFromMirror(0u, kLocalMemoryBytes);
            return cleared;
        }

        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            return m_cpu.ConsumeLocalToHostBytes(dst, maxBytes);
        }

        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            auto *self = const_cast<Backend *>(this);
            std::lock_guard<std::mutex> lock(self->m_mutex);
            self->flushUpload();
            self->readbackVram();
            self->m_cpu.TextureFlush();
            return self->m_cpu.ReadVram(psm, base, bw, x, y);
        }

        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            readbackVram();
            m_cpu.WriteVram(psm, base, bw, x, y, value);
            uploadFromMirror(0u, kLocalMemoryBytes);
        }

        void SnapshotVram(std::vector<uint8_t> &out) const override
        {
            auto *self = const_cast<Backend *>(this);
            std::lock_guard<std::mutex> lock(self->m_mutex);
            self->flushUpload();
            self->readbackVram();
            self->m_cpu.SnapshotVram(out);
        }

        GSTransferSnapshot GetTransferSnapshot() const override
        {
            auto *self = const_cast<Backend *>(this);
            std::lock_guard<std::mutex> lock(self->m_mutex);
            self->flushUpload();
            if (m_cpuTransfer)
                return self->m_cpu.GetTransferSnapshot();
            return m_transferState;
        }

    private:
        struct Target
        {
            bool depth = false;
            uint32_t block = 0, bw = 0;
            uint8_t psm = 0;
            uint32_t width = 0, height = 0;
            // Rows [0, usedRows) are drawn or about to be; the image mirrors
            // memory only there, and [beginByte, endByte) covers them.
            uint32_t usedRows = 0;
            uint32_t beginByte = 0, endByte = 0;
            // Rows drawn that memory lacks, and rows whose image is stale.
            uint32_t dirtyY0 = ~0u, dirtyY1 = 0;
            uint32_t staleY0 = ~0u, staleY1 = 0;
            uint64_t drawSeq = 0;
            GsGpu::Target *gpu = nullptr;
            bool gpuDirty() const { return dirtyY0 <= dirtyY1; }
            bool stale() const { return staleY0 <= staleY1; }
        };

        // ------------------------------------------------------- targets

        Target &findOrCreateTarget(bool depth, uint32_t block, uint32_t bw, uint8_t psm)
        {
            const bool bits16 = is16Bit(psm);
            for (auto &target : m_targets)
            {
                if (target->depth == depth && target->block == block && target->bw == std::max<uint32_t>(bw, 1u) &&
                    is16Bit(target->psm) == bits16)
                {
                    if (target->psm != psm)
                    {
                        // Same layout class, other format (CT32 <-> CT24): the
                        // image means something else now.
                        resolveTarget(*target);
                        target->psm = psm;
                        if (target->usedRows != 0u)
                        {
                            target->staleY0 = 0u;
                            target->staleY1 = target->usedRows - 1u;
                        }
                    }
                    return *target;
                }
            }
            auto target = std::make_unique<Target>();
            target->depth = depth;
            target->block = block;
            target->bw = std::max<uint32_t>(bw, 1u);
            target->psm = psm;
            target->width = target->bw * 64u;
            const uint32_t bytesPerPixel = bits16 ? 2u : 4u;
            const uint32_t available = kLocalMemoryBytes - std::min(kLocalMemoryBytes, block * 256u);
            target->height = std::clamp<uint32_t>(available / (target->width * bytesPerPixel), 1u, kMaxTargetHeight);
            target->gpu = m_gpu->makeTarget(depth, target->width, target->height);
            if (target->gpu == nullptr)
                std::cerr << "[gs:vk] render target " << target->width << "x" << target->height
                          << " failed: " << m_gpu->error() << std::endl;
            m_targets.push_back(std::move(target));
            return *m_targets.back();
        }

        Target &colorTarget(const GSFrameReg &frame) { return findOrCreateTarget(false, frame.fbp * 32u, frame.fbw, frame.psm); }
        Target &depthTarget(const GSZbufReg &zbuf, uint32_t bw) { return findOrCreateTarget(true, zbuf.zbp * 32u, bw, zbuf.psm); }

        void loadRows(Target &target, uint32_t y0, uint32_t rows)
        {
            if (rows == 0u || target.gpu == nullptr)
                return;
            ++m_statLoads;
            m_gpu->loadRows(*target.gpu, target.block, target.bw, target.psm, y0, rows);
        }

        void resolveTarget(Target &target)
        {
            if (!target.gpuDirty())
                return;
            if (target.gpu != nullptr)
            {
                const uint32_t y0 = target.dirtyY0;
                const uint32_t rows = std::min(target.dirtyY1, target.height - 1u) - y0 + 1u;
                m_gpu->resolveRows(*target.gpu, target.block, target.bw, target.psm, y0, rows);
                m_mirrorStale = true;
                if (m_repl.active())
                {
                    uint32_t begin = 0, end = 0;
                    rowsToBytes(target, y0, y0 + rows - 1u, begin, end);
                    m_repl.pagesWritten(begin, end, true);
                }
                ++m_statResolves;
            }
            target.dirtyY0 = ~0u;
            target.dirtyY1 = 0;
        }

        void rowsToBytes(const Target &target, uint32_t y0, uint32_t y1, uint32_t &begin, uint32_t &end) const
        {
            const PageShape shape = pageShape(target.psm);
            const uint32_t rowBytes = (target.bw * 64u + shape.width - 1u) / shape.width * kPageBytes;
            const uint32_t baseBytes = target.block * 256u;
            const uint32_t base = baseBytes & ~(kPageBytes - 1u);
            const uint32_t misalign = (baseBytes & (kPageBytes - 1u)) != 0u ? kPageBytes : 0u;
            begin = static_cast<uint32_t>(std::min<uint64_t>(base + uint64_t(y0 / shape.height) * rowBytes, kLocalMemoryBytes));
            end = static_cast<uint32_t>(
                std::min<uint64_t>(base + uint64_t(y1 / shape.height + 1u) * rowBytes + misalign, kLocalMemoryBytes));
        }

        bool bytesToRows(const Target &target, uint32_t begin, uint32_t end, uint32_t &y0, uint32_t &y1) const
        {
            const uint32_t lo = std::max(begin, target.beginByte), hi = std::min(end, target.endByte);
            if (lo >= hi || target.usedRows == 0u)
                return false;
            const PageShape shape = pageShape(target.psm);
            const uint32_t rowBytes = (target.bw * 64u + shape.width - 1u) / shape.width * kPageBytes;
            const uint32_t baseBytes = target.block * 256u;
            const uint32_t base = baseBytes & ~(kPageBytes - 1u);
            const uint32_t misalign = (baseBytes & (kPageBytes - 1u)) != 0u ? kPageBytes : 0u;
            const uint32_t first = (std::max(lo, base + misalign) - misalign - base) / rowBytes;
            const uint32_t last = (hi - 1u - base) / rowBytes;
            y0 = first * shape.height;
            y1 = std::min((last + 1u) * shape.height - 1u, target.usedRows - 1u);
            return y0 <= y1;
        }

        // Drawn rows of any target overlapping [begin, end) go to memory.
        void resolveRange(uint32_t beginByte, uint32_t endByte)
        {
            if (!m_inFlush)
                flushBatch();
            for (auto &target : m_targets)
            {
                if (!target->gpuDirty())
                    continue;
                uint32_t begin = 0, end = 0;
                rowsToBytes(*target, target->dirtyY0, target->dirtyY1, begin, end);
                if (begin < endByte && beginByte < end)
                    resolveTarget(*target);
            }
        }

        void markStaleRows(Target &target, uint32_t beginByte, uint32_t endByte)
        {
            uint32_t y0 = 0, y1 = 0;
            if (!bytesToRows(target, beginByte, endByte, y0, y1))
                return;
            if (target.gpuDirty())
                resolveTarget(target); // keep its drawn rows; memory there is current
            target.staleY0 = std::min(target.staleY0, y0);
            target.staleY1 = std::max(target.staleY1, y1);
        }

        void loadStaleRows(Target &target, uint32_t needY0 = 0u, uint32_t needY1 = ~0u)
        {
            if (!target.stale())
                return;
            uint32_t y0 = target.staleY0, y1 = std::min(target.staleY1, target.usedRows - 1u);
            if (y0 > y1)
            {
                target.staleY0 = ~0u;
                target.staleY1 = 0;
                return;
            }
            const uint32_t a = std::max(y0, needY0), b = std::min(y1, needY1);
            if (a > b)
                return; // nothing needed is stale
            if (a == y0 && b < y1)
            {
                target.staleY0 = b + 1u; // the tail stays stale
                y1 = b;
            }
            else if (b == y1 && a > y0)
            {
                target.staleY1 = a - 1u; // the head stays stale
                y0 = a;
            }
            else
            {
                target.staleY0 = ~0u;
                target.staleY1 = 0;
            }
            uint32_t begin = 0, end = 0;
            rowsToBytes(target, y0, y1, begin, end);
            resolveRange(begin, end); // other targets' data there
            loadRows(target, y0, y1 - y0 + 1u);
        }

        void vramWroteRange(uint32_t beginByte, uint32_t endByte)
        {
            for (auto &target : m_targets)
                markStaleRows(*target, beginByte, endByte);
        }

        void growTarget(Target &target, uint32_t needRows)
        {
            const uint32_t oldRows = target.usedRows;
            const uint32_t newRows = std::min(needRows, target.height);
            if (newRows <= oldRows)
                return;
            uint32_t begin = 0, end = 0;
            rowsToBytes(target, oldRows, newRows - 1u, begin, end);
            resolveRange(begin, end);
            target.usedRows = newRows;
            bufferRange(target.block, target.bw, newRows, target.psm, target.beginByte, target.endByte);
            loadRows(target, oldRows, newRows - oldRows);
        }

        void prepareTargetForDraw(Target &target, int32_t drawY0, int32_t drawY1)
        {
            growTarget(target, static_cast<uint32_t>(std::max(0, drawY1 + 1)));
            if (drawY1 >= drawY0 && drawY1 >= 0 && target.usedRows != 0u)
            {
                uint32_t begin = 0, end = 0;
                rowsToBytes(target, static_cast<uint32_t>(std::max(0, drawY0)),
                            std::min(static_cast<uint32_t>(drawY1), target.usedRows - 1u), begin, end);
                // Other views of the memory drawn here: their drawn data goes
                // to memory first (oldest first, the newest wins), this target
                // picks it up, and they go stale.
                std::vector<Target *> pending;
                for (auto &other : m_targets)
                {
                    if (other.get() == &target || other->usedRows == 0u || !other->gpuDirty())
                        continue;
                    uint32_t y0 = 0, y1 = 0;
                    if (bytesToRows(*other, begin, end, y0, y1))
                        pending.push_back(other.get());
                }
                if (!pending.empty())
                {
                    std::vector<std::pair<uint32_t, uint32_t>> ranges;
                    for (Target *other : pending)
                    {
                        uint32_t b = 0, e = 0;
                        rowsToBytes(*other, other->dirtyY0, other->dirtyY1, b, e);
                        ranges.emplace_back(b, e);
                    }
                    if (target.gpuDirty())
                        pending.push_back(&target);
                    std::sort(pending.begin(), pending.end(),
                              [](const Target *a, const Target *b) { return a->drawSeq < b->drawSeq; });
                    for (Target *t : pending)
                        resolveTarget(*t);
                    for (const auto &range : ranges)
                        markStaleRows(target, range.first, range.second);
                }
                for (auto &other : m_targets)
                    if (other.get() != &target)
                        markStaleRows(*other, begin, end);
                const uint32_t y0 = static_cast<uint32_t>(std::max(0, drawY0)), y1 = static_cast<uint32_t>(drawY1);
                loadStaleRows(target, y0, y1);
                if (target.stale())
                {
                    const uint32_t d0 = std::min(target.dirtyY0, y0),
                                   d1 = target.gpuDirty() ? std::max(target.dirtyY1, y1) : y1;
                    if (target.staleY0 <= d1 && d0 <= target.staleY1)
                        loadStaleRows(target);
                }
                return;
            }
            loadStaleRows(target);
        }

        // Local memory -> the CPU copy (presentation, local->host, reads).
        void readbackVram()
        {
            flushBatch();
            resolveRange(0u, kLocalMemoryBytes);
            if (!m_vram)
                return;
            if (m_mirrorStale)
            {
                ++m_statReadbacks;
                if (!m_gpu->downloadVram(m_vram))
                    reportFailure();
                m_mirrorStale = false;
                m_repl.allPagesCurrent();
            }
            else if (!m_gpu->flush())
                reportFailure();
        }

        // The CPU copy -> local memory (after the CPU changed it).
        void uploadFromMirror(uint32_t beginByte, uint32_t endByte)
        {
            if (!m_vram || beginByte >= endByte)
                return;
            flushBatch();
            m_gpu->uploadVram(beginByte, endByte - beginByte, m_vram + beginByte);
            vramWroteRange(beginByte, endByte);
            m_repl.pagesWritten(beginByte, endByte, false);
        }

        // ------------------------------------------------------- draws

        void submitPrimitive(const GSDrawState &state, const GSVertex *vertices, uint8_t vertexCount)
        {
            const GSPrimType type = state.prim.type;
            if (type == GS_PRIM_POINT || type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP)
            {
                // As the GL renderer: a point is a pixel square, a line a
                // one-pixel-wide quad.
                GSDrawState tri = state;
                tri.prim.type = GS_PRIM_TRIANGLE;
                GSVertex q[4];
                if (type == GS_PRIM_POINT)
                {
                    if (vertexCount < 1u)
                        return;
                    for (int i = 0; i < 4; ++i)
                        q[i] = vertices[0];
                    q[1].x += 1.0f;
                    q[2].y += 1.0f;
                    q[3].x += 1.0f;
                    q[3].y += 1.0f;
                }
                else
                {
                    if (vertexCount < 2u)
                        return;
                    const GSVertex &a = vertices[0], &b = vertices[1];
                    const float dx = b.x - a.x, dy = b.y - a.y;
                    const float len = std::sqrt(dx * dx + dy * dy);
                    if (!(len > 0.0f))
                        return;
                    const float nx = -dy / len * 0.5f, ny = dx / len * 0.5f;
                    q[0] = a;
                    q[1] = a;
                    q[2] = b;
                    q[3] = b;
                    q[0].x += nx;
                    q[0].y += ny;
                    q[1].x -= nx;
                    q[1].y -= ny;
                    q[2].x += nx;
                    q[2].y += ny;
                    q[3].x -= nx;
                    q[3].y -= ny;
                    if (!state.prim.iip)
                        q[0].r = q[1].r = b.r, q[0].g = q[1].g = b.g, q[0].b = q[1].b = b.b, q[0].a = q[1].a = b.a;
                }
                const GSVertex t0[3] = {q[0], q[1], q[2]};
                const GSVertex t1[3] = {q[1], q[3], q[2]};
                submitPrimitive(tri, t0, 3u);
                submitPrimitive(tri, t1, 3u);
                return;
            }
            const GSDrawState key = batchKey(state);
            if (m_haveKey && !(key == m_key && m_keyClutSlot == m_currentClutSlot))
                flushBatch();
            if (!m_haveKey)
            {
                m_key = key;
                m_keyState = state;
                m_keyClutSlot = m_currentClutSlot;
                m_haveKey = true;
            }
            appendPrimitive(state, vertices, vertexCount, m_gpu->scale(), m_vertices);
        }

        bool skipForMotionBlur() const
        {
            // Settings > Motion blur off: the draws that read the game's blur
            // buffers are dropped, as in the GL renderer (see its flushBatch).
            if (!g_gsMotionBlurOff.load(std::memory_order_relaxed))
                return false;
            const uint32_t base0 = g_gsMotionBlurBase[0].load(std::memory_order_relaxed);
            const uint32_t base1 = g_gsMotionBlurBase[1].load(std::memory_order_relaxed);
            const uint32_t tbp = m_keyState.context.tex0.tbp0;
            constexpr uint32_t kTrailBlend = 0u | (1u << 2) | (2u << 4) | (1u << 6); // A=Cs B=Cd C=FIX D=Cd
            const bool trailFromFront = g_gsMotionBlurFrontTrail.load(std::memory_order_relaxed) && tbp == 0u &&
                                        m_keyState.prim.tme && m_keyState.prim.abe &&
                                        (m_keyState.context.alpha & 0xFFu) == kTrailBlend &&
                                        m_keyState.context.frame.fbp == 140u;
            return tbp == base0 || tbp == base1 || trailFromFront;
        }

        void flushBatch()
        {
            if (m_vertices.empty() || m_inFlush)
            {
                if (!m_inFlush)
                {
                    m_vertices.clear();
                    m_haveKey = false;
                }
                return;
            }
            const GSDrawState &state = m_keyState;
            const GSContext &ctx = state.context;
            const uint32_t ztst = static_cast<uint32_t>((ctx.test >> 17) & 3u);
            if (ztst == 0u || skipForMotionBlur()) // ZTST NEVER draws nothing
            {
                m_vertices.clear();
                m_haveKey = false;
                return;
            }
            m_inFlush = true;
            float minY = m_vertices[0].y, maxY = m_vertices[0].y;
            for (const Vertex &v : m_vertices)
            {
                minY = std::min(minY, v.y);
                maxY = std::max(maxY, v.y);
            }
            const int32_t batchY0 = static_cast<int32_t>(std::floor(minY));
            const int32_t batchY1 = static_cast<int32_t>(std::ceil(maxY)) - 1; // an edge at y covers rows < y

            Target &color = colorTarget(ctx.frame);
            const bool useDepth = ztst != 1u || !ctx.zbuf.zmask;
            Target *depth = useDepth ? &depthTarget(ctx.zbuf, ctx.frame.fbw) : nullptr;
            const int32_t drawY0 = std::max<int32_t>(ctx.scissor.y0, batchY0);
            const int32_t drawY1 = std::min<int32_t>(ctx.scissor.y1, batchY1);
            prepareTargetForDraw(color, drawY0, drawY1);
            if (depth)
                prepareTargetForDraw(*depth, drawY0, drawY1);
            DrawSetup setup = describeDraw(state, color.width, color.height, m_keyClutSlot);
            // Fix tree transparency, under the GL renderer's conditions: alpha
            // test on, AFAIL FB_ONLY (colour kept, depth written in error),
            // depth tested and written.
            {
                const uint64_t test = ctx.test;
                const uint32_t comparison = static_cast<uint32_t>((test >> 1) & 7u);
                if (g_gsFixTreeTransparency.load(std::memory_order_relaxed) && (test & 1u) != 0u &&
                    ((test >> 12) & 3u) == 1u && comparison != 1u && setup.pipeline.depth &&
                    setup.pipeline.depthWrite)
                {
                    if (comparison == 0u)
                        setup.pipeline.depthWrite = false; // every fragment fails
                    else
                        setup.alphaSplit = 2u;
                }
            }
            // Texture: a colour target holding it is sampled directly, which
            // keeps an upscaled picture's detail through render-to-texture
            // passes (LCS's colour filter copies the scene this way);
            // otherwise it is read from local memory, where targets drawn
            // over it go first.
            Target *source = nullptr;
            uint32_t replacement = 0u, replSampler = 0u;
            if (state.prim.tme)
            {
                static const bool s_vramTextures = std::getenv("PS2X_GS_GPU_NO_RT_TEXTURE") != nullptr;
                if (!s_vramTextures)
                    source = textureSourceTarget(state, ctx, color, setup.readsTarget);
                if (source == nullptr && m_repl.active())
                {
                    m_repl.uploadLoaded();
                    replacement = m_repl.lookup(state);
                }
                if (source != nullptr)
                    setup.params.flags3[3] = static_cast<int32_t>(m_gpu->scale());
                else if (replacement != 0u)
                {
                    // Sampled from the pack's image, not local memory; the
                    // game's filter and wrap modes (region modes never match).
                    setup.params.flags3[2] = 1;
                    replSampler = (state.linearFilter ? 4u : 0u) | ((ctx.clamp & 3u) == 1u ? 2u : 0u) |
                                  (((ctx.clamp >> 2) & 3u) == 1u ? 1u : 0u);
                }
                else
                {
                    uint32_t begin = 0, end = 0;
                    bufferRange(ctx.tex0.tbp0, ctx.tex0.tbw, state.textureHeight, ctx.tex0.psm, begin, end);
                    resolveRange(begin, end);
                }
            }
            if (setup.alphaSplit == 2u)
            {
                // The Stories foliage state: source-alpha blending, GEQUAL,
                // ATST GEQUAL 120, no DATE: the whole batch in two passes
                // (intersecting leaves may blend out of primitive order).
                static const bool s_ordered = std::getenv("PS2X_GS_ORDERED_ALPHA_FAIL") != nullptr;
                const uint64_t test = ctx.test;
                if (!s_ordered && state.prim.tme && state.prim.abe && (ctx.alpha & 0xFFu) == 0x44u &&
                    ((test >> 17) & 3u) == 2u && (test & (1u << 14)) == 0u && ((test >> 1) & 7u) == 5u &&
                    ((test >> 4) & 0xFFu) == 120u && source != &color)
                    setup.alphaSplit = 1u;
            }
            if (color.gpu != nullptr && (depth == nullptr || depth->gpu != nullptr) &&
                (source == nullptr || source->gpu != nullptr))
            {
                m_gpu->draw(*color.gpu, depth ? depth->gpu : nullptr, setup, m_vertices.data(), m_vertices.size(),
                            source ? source->gpu : nullptr, replacement, replSampler);
                m_statReplDraws += replacement != 0u ? 1u : 0u;
                m_statRtTextures += source != nullptr ? 1u : 0u;
                m_statAlphaSplits += setup.alphaSplit != 0u ? 1u : 0u;
                ++m_statDraws;
                // Rows drawn: the scissor (clipped to the target) and the batch.
                const int32_t y0 = std::max(setup.scissor[1], drawY0);
                const int32_t y1 = std::min(setup.scissor[3], drawY1);
                if (y1 >= y0)
                {
                    auto markDirty = [&](Target &target)
                    {
                        target.drawSeq = ++m_drawSeq;
                        target.dirtyY0 = std::min<uint32_t>(target.dirtyY0, static_cast<uint32_t>(std::max(0, y0)));
                        target.dirtyY1 = std::max<uint32_t>(
                            target.dirtyY1, std::min<uint32_t>(static_cast<uint32_t>(y1), target.height - 1u));
                    };
                    markDirty(color);
                    if (depth && !ctx.zbuf.zmask)
                        markDirty(*depth);
                }
            }
            m_inFlush = false;
            m_vertices.clear();
            m_haveKey = false;
            if (!m_gpu->ok())
                reportFailure();
        }

        // The GL renderer's textureSourceTarget: a colour target at the
        // texture's address, width and (16- or 32-bit) format, brought up to
        // date for the rows the batch samples.
        Target *textureSourceTarget(const GSDrawState &state, const GSContext &ctx, Target &color, bool readsTarget)
        {
            const uint32_t tpsm = ctx.tex0.psm;
            const bool tex16 = tpsm == PSM_CT16 || tpsm == PSM_CT16S;
            const bool tex32 = tpsm == PSM_CT32 || tpsm == PSM_CT24;
            if (!tex16 && !tex32)
                return nullptr; // palettized / Z reinterpretations read local memory
            const uint32_t rows = state.textureHeight;
            // The rows the batch samples, from its texture coordinates (texel
            // v = t / q * height). Unknown (wrapping, region modes, q <= 0):
            // the whole texture.
            uint32_t needY0 = 0u, needY1 = rows - 1u;
            {
                const uint32_t wmt = static_cast<uint32_t>((ctx.clamp >> 2) & 3u);
                const float texH = static_cast<float>(rows);
                float vMin = 1e30f, vMax = -1e30f;
                bool known = wmt <= 1u && !m_vertices.empty();
                for (const Vertex &v : m_vertices)
                {
                    if (!(v.q > 0.0f))
                    {
                        known = false;
                        break;
                    }
                    const float tv = v.t / v.q * texH;
                    vMin = std::min(vMin, tv);
                    vMax = std::max(vMax, tv);
                }
                if (known && wmt == 0u && (vMin < 0.0f || vMax > texH))
                    known = false; // REPEAT only stays inside when the range does
                if (known && vMin == vMin && vMax == vMax)
                {
                    // A texel either side for bilinear filtering.
                    needY0 = static_cast<uint32_t>(std::clamp(std::floor(vMin) - 1.0f, 0.0f, texH - 1.0f));
                    needY1 = static_cast<uint32_t>(std::clamp(std::ceil(vMax) + 1.0f, 0.0f, texH - 1.0f));
                }
            }
            for (auto &candidate : m_targets)
            {
                Target &target = *candidate;
                if (target.depth || target.block != ctx.tex0.tbp0 ||
                    target.bw != std::max<uint32_t>(ctx.tex0.tbw, 1u) || target.usedRows == 0u)
                    continue;
                if (tex16 ? target.psm != tpsm : (target.psm != PSM_CT32 && target.psm != PSM_CT24))
                    continue;
                // A draw blending with its own target and sampling it as the
                // texture would need two copies: local memory instead.
                if (rows > target.height || (&target == &color && readsTarget))
                    return nullptr;
                growTarget(target, needY1 + 1u);
                loadStaleRows(target, needY0, needY1);
                return &target;
            }
            return nullptr;
        }

        // ------------------------------------------------------- CLUT

        void loadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
        {
            const bool fourBit = tex0.psm == PSM_T4 || tex0.psm == PSM_T4HL || tex0.psm == PSM_T4HH;
            const bool eightBit = tex0.psm == PSM_T8 || tex0.psm == PSM_T8H;
            bool load = fourBit || eightBit;
            if (load)
            {
                switch (tex0.cld)
                {
                case 1u:
                    break;
                case 2u:
                    m_clutCbp[0] = tex0.cbp;
                    break;
                case 3u:
                    m_clutCbp[1] = tex0.cbp;
                    break;
                case 4u:
                    load = m_clutCbp[0] != tex0.cbp;
                    m_clutCbp[0] = tex0.cbp;
                    break;
                case 5u:
                    load = m_clutCbp[1] != tex0.cbp;
                    m_clutCbp[1] = tex0.cbp;
                    break;
                default:
                    load = false;
                    break;
                }
            }
            const bool sixteenBit = tex0.cpsm == PSM_CT16 || tex0.cpsm == PSM_CT16S;
            const bool thirtyTwoBit = tex0.cpsm == PSM_CT32 || tex0.cpsm == PSM_CT24;
            if (!load || !(sixteenBit || thirtyTwoBit))
                return;
            // Queued draws read the current palette.
            flushBatch();
            uint32_t begin = 0, end = 0;
            const uint32_t sourceWidth = tex0.csm == 0u ? 1u : std::max<uint32_t>(texclut.cbw, 1u);
            const uint32_t sourceRows = tex0.csm == 0u ? 16u : static_cast<uint32_t>(texclut.cov) + 1u;
            bufferRange(tex0.cbp, sourceWidth, sourceRows, tex0.cpsm, begin, end);
            resolveRange(begin, end);
            // A new slot starting as a copy of the current palette: a load
            // writes only part of the table.
            const uint32_t slot = m_clutNextSlot;
            m_clutNextSlot = m_clutNextSlot + 1u < GsGpu::kClutSlots ? m_clutNextSlot + 1u : 1u;
            m_gpu->copyClutSlot(m_currentClutSlot, slot);
            m_gpu->clutLoad(tex0.cpsm, tex0.cbp, tex0.csm, tex0.csa, texclut.cbw, texclut.cou, texclut.cov, fourBit,
                            slot);
            m_currentClutSlot = slot;
            ++m_statCluts;
        }

        // ------------------------------------------------------- transfers

        void beginTransfer(const GSTransferCommand &command)
        {
            flushBatch();
            m_transfer = command;
            m_cpuTransfer = false;
            m_transferState = {};
            m_transferState.x = command.trxpos.dsax;
            m_transferState.y = command.trxpos.dsay;
            m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * command.trxreg.rrh;
            m_transferState.direction = command.direction;
            m_uploadMirrored = command.direction == 0u && m_repl.active();
            if (m_uploadMirrored)
                m_cpu.BeginTransfer(command); // keeps the CPU copy (texture hashing) in step
            const auto &buf = command.bitbltbuf;
            if (command.direction == 0u || command.direction == 2u)
            {
                uint32_t begin = 0, end = 0;
                bufferRange(buf.dbp, buf.dbw, static_cast<uint32_t>(command.trxpos.dsay) + command.trxreg.rrh,
                            buf.dpsm, begin, end);
                resolveRange(begin, end);
            }
            if (command.direction == 1u || command.direction == 2u)
            {
                uint32_t begin = 0, end = 0;
                bufferRange(buf.sbp, buf.sbw, static_cast<uint32_t>(command.trxpos.ssay) + command.trxreg.rrh,
                            buf.spsm, begin, end);
                resolveRange(begin, end);
            }
            if (command.direction == 1u)
            {
                // Local -> host: the CPU renderer reads it from the CPU copy.
                readbackVram();
                m_cpu.BeginTransfer(command);
                m_cpuTransfer = true;
            }
            else if (command.direction == 2u)
            {
                const uint32_t rrw = command.trxreg.rrw, rrh = command.trxreg.rrh;
                uint32_t srcBegin = 0, srcEnd = 0, dstBegin = 0, dstEnd = 0;
                bufferRange(buf.sbp, buf.sbw, command.trxpos.ssay + rrh, buf.spsm, srcBegin, srcEnd);
                bufferRange(buf.dbp, buf.dbw, command.trxpos.dsay + rrh, buf.dpsm, dstBegin, dstEnd);
                const bool overlap = srcBegin < dstEnd && dstBegin < srcEnd;
                m_gpu->localToLocal(buf.sbp, buf.sbw, buf.spsm, command.trxpos.ssax, command.trxpos.ssay, buf.dbp,
                                    buf.dbw, buf.dpsm, command.trxpos.dsax, command.trxpos.dsay, rrw, rrh,
                                    command.trxpos.dir, overlap);
                m_mirrorStale = true;
                vramWroteRange(dstBegin, dstEnd);
                m_repl.pagesWritten(dstBegin, dstEnd, true);
                m_transferState.copiedPixels = m_transferState.totalPixels;
                m_transferState.direction = 3u;
                ++m_statTransfers;
            }
            else if (command.direction == 0u && (m_transferState.totalPixels == 0u || command.trxreg.rrw == 0u))
            {
                m_transferState.direction = 3u;
            }
        }

        void uploadImage(const uint8_t *data, uint32_t sizeBytes)
        {
            if (!data || sizeBytes == 0u || m_transferState.direction != 0u)
                return;
            const uint32_t bits = bitsPerPixel(m_transfer.bitbltbuf.dpsm);
            const uint32_t remaining = m_transferState.totalPixels - m_transferState.copiedPixels;
            uint32_t pixels = 0;
            if (bits == 4u)
                pixels = std::min<uint32_t>(remaining, sizeBytes * 2u);
            else
                pixels = std::min<uint32_t>(remaining, sizeBytes / (bits / 8u));
            if (pixels == 0u)
                return;
            const uint32_t streamBytes = bits == 4u ? (pixels + 1u) / 2u : pixels * (bits / 8u);
            flushBatch();
            // The game sends a transfer in many small packets: they collect
            // here and go to the GPU as one pass (flushUpload) before anything
            // else happens. A 4-bit packet of an odd pixel count ends the
            // transfer, so the stream stays byte-aligned.
            if (m_pendingPixels == 0u)
            {
                m_pendingFirst = m_transferState.copiedPixels;
                const auto &buf = m_transfer.bitbltbuf;
                uint32_t begin = 0, end = 0;
                bufferRange(buf.dbp, buf.dbw,
                            static_cast<uint32_t>(m_transfer.trxpos.dsay) + m_transfer.trxreg.rrh, buf.dpsm, begin,
                            end);
                // Drawn rows there go to memory before the upload covers them.
                resolveRange(begin, end);
                vramWroteRange(begin, end);
                m_pendingBegin = begin;
                m_pendingEnd = end;
            }
            if (m_uploadMirrored)
                m_cpu.UploadImage(data, sizeBytes);
            m_pending.insert(m_pending.end(), data, data + streamBytes);
            m_pendingPixels += pixels;
            m_transferState.copiedPixels += pixels;
            if (m_pending.size() >= kPendingLimit)
                flushUpload();
            if (m_transferState.copiedPixels >= m_transferState.totalPixels)
            {
                m_transferState.direction = 3u;
                m_transferState.totalPixels = 0u;
            }
            else
            {
                const uint32_t rrw = m_transfer.trxreg.rrw;
                m_transferState.x = m_transfer.trxpos.dsax + (m_transferState.copiedPixels % rrw);
                m_transferState.y = m_transfer.trxpos.dsay + (m_transferState.copiedPixels / rrw);
            }
        }

        void flushUpload()
        {
            if (m_pendingPixels == 0u)
                return;
            const auto &buf = m_transfer.bitbltbuf;
            m_gpu->hostToLocal(buf.dbp, buf.dbw, buf.dpsm, m_transfer.trxpos.dsax, m_transfer.trxpos.dsay,
                               m_transfer.trxreg.rrw, m_pendingFirst, m_pendingPixels, m_pending.data(),
                               m_pending.size());
            m_mirrorStale = true;
            m_repl.pagesWritten(m_pendingBegin, m_pendingEnd, !m_uploadMirrored);
            ++m_statTransfers;
            // Anything that went stale since (a target that grew over it) is
            // marked again: the data is in memory only now.
            vramWroteRange(m_pendingBegin, m_pendingEnd);
            m_pending.clear();
            m_pendingPixels = 0u;
        }

        // PS2X_VK_CHECK (debug): a colour target with nothing drawn and
        // nothing stale must hold what memory holds - resolving it changes
        // no byte. A difference means the row tracking lost a write.
        void checkTargets()
        {
            static uint64_t s_calls = 0;
            static const uint64_t s_every = std::max(1, std::atoi(std::getenv("PS2X_VK_CHECK")));
            if (++s_calls % s_every != 0u || !m_vram)
                return;
            std::vector<uint8_t> before(kLocalMemoryBytes), after(kLocalMemoryBytes);
            if (!m_gpu->downloadVram(before.data()))
                return;
            for (auto &t : m_targets)
            {
                if (t->depth || t->usedRows == 0u || t->gpu == nullptr || t->gpuDirty())
                    continue;
                // Rows that are not stale.
                std::vector<std::pair<uint32_t, uint32_t>> rows;
                if (!t->stale())
                    rows.push_back({0u, t->usedRows - 1u});
                else
                {
                    if (t->staleY0 > 0u)
                        rows.push_back({0u, t->staleY0 - 1u});
                    if (t->staleY1 + 1u < t->usedRows)
                        rows.push_back({t->staleY1 + 1u, t->usedRows - 1u});
                }
                for (const auto &r : rows)
                {
                    m_gpu->resolveRows(*t->gpu, t->block, t->bw, t->psm, r.first, r.second - r.first + 1u);
                    if (!m_gpu->downloadVram(after.data()))
                        return;
                    uint32_t diff = 0, first = ~0u;
                    for (uint32_t i = 0; i < kLocalMemoryBytes; ++i)
                        if (before[i] != after[i])
                        {
                            ++diff;
                            first = std::min(first, i);
                        }
                    if (diff != 0u)
                    {
                        std::fprintf(stderr,
                                     "[gs:vk:check] present %llu: target block %u bw %u psm 0x%02x %ux%u rows %u-%u "
                                     "(used %u, stale %d %u-%u) differs from memory in %u bytes from 0x%x\n",
                                     (unsigned long long)s_calls, t->block, t->bw, t->psm, t->width, t->height,
                                     r.first, r.second, t->usedRows, t->stale() ? 1 : 0, t->staleY0, t->staleY1, diff,
                                     first);
                        m_gpu->uploadVram(0u, kLocalMemoryBytes, before.data());
                    }
                }
            }
            m_gpu->flush();
            for (auto &t : m_targets)
                m_checked += (!t->depth && t->usedRows != 0u && !t->gpuDirty()) ? 1u : 0u;
        }

        // ------------------------------------------------------- texture packs

        // Between frames: a changed pack index (mods enabled, prompt art
        // rewritten). Becoming active, the CPU copy is brought up to date:
        // hashing reads it, and uploads keep it so from here on.
        void updateReplacements()
        {
            switch (m_repl.update())
            {
            case gsrepl::Matcher::Change::Activated:
                readbackVram();
                m_repl.allPagesCurrent();
                break;
            default:
                break;
            }
            m_repl.beginFrame();
        }

        // ------------------------------------------------------- presentation

        // The GL renderer's upscalePresentation, without its blur, overlay
        // mask and interpolation: each enabled circuit has to read a target
        // the GPU drew, else the CPU path composes.
        bool composeOnGpu(const GSPresentationRequest &request, PresentationFrame &frame)
        {
            static const bool s_cpuCompose = []()
            {
                const char *env = std::getenv("PS2X_GS_GPU_COMPOSE");
                return env != nullptr && std::atoi(env) == 0;
            }();
            static const bool s_fieldBob = std::getenv("PS2X_FIELD_BOB") != nullptr;
            if ((s_cpuCompose && m_gpu->scale() == 1u) || s_fieldBob)
                return (m_composeWhy = "disabled by environment"), false;
            flushBatch();
            auto circuit = [&](uint64_t dispfb, uint64_t display, GsGpu::Circuit &out, Target *&owner) -> bool
            {
                const uint32_t fbp = static_cast<uint32_t>(dispfb & 0x1FFu);
                const uint32_t fbw = static_cast<uint32_t>((dispfb >> 9) & 0x3Fu);
                const uint8_t psm = static_cast<uint8_t>((dispfb >> 15) & 0x1Fu);
                out.x = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu);
                out.y = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
                const uint32_t dw = static_cast<uint32_t>((display >> 32) & 0x0FFFu);
                const uint32_t dh = static_cast<uint32_t>((display >> 44) & 0x07FFu);
                const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0x0Fu);
                out.width = (dw + 1u) / (magh + 1u);
                out.height = dh + 1u;
                if (out.width < 64u || out.height < 64u || out.width > 640u || out.height > 512u)
                    return (m_composeWhy = "display size out of range"), false;
                for (auto &candidate : m_targets)
                {
                    Target &target = *candidate;
                    if (target.depth || target.block != fbp * 32u || target.bw != std::max<uint32_t>(fbw, 1u) ||
                        is16Bit(target.psm) != is16Bit(psm) || target.gpu == nullptr)
                        continue;
                    if (out.x + out.width > target.width || out.y + out.height > target.usedRows)
                        return (m_composeWhy = "display extends past the drawn buffer"), false;
                    out.target = target.gpu;
                    owner = &target;
                    return true;
                }
                return (m_composeWhy = "display buffer not drawn by the GPU"), false;
            };
            const bool crt1 = (request.pmode & 1u) != 0u, crt2 = (request.pmode & 2u) != 0u;
            GsGpu::Circuit c1, c2;
            Target *t1 = nullptr, *t2 = nullptr;
            if ((crt1 && !circuit(request.dispfb1, request.display1, c1, t1)) ||
                (crt2 && !circuit(request.dispfb2, request.display2, c2, t2)) || (!crt1 && !crt2))
                return (!crt1 && !crt2 ? (m_composeWhy = "no display circuit") : m_composeWhy), false;
            // A game-specific display source substitution (GS frontend) is the
            // CPU path's.
            if (request.hasPreferredSource && !(crt1 && crt2) &&
                request.preferredDestFbp == (crt1 ? t1 : t2)->block / 32u)
                return (m_composeWhy = "preferred display source"), false;
            if (crt1)
                loadStaleRows(*t1, c1.y, c1.y + c1.height - 1u);
            if (crt2)
                loadStaleRows(*t2, c2.y, c2.y + c2.height - 1u);
            const bool both = crt1 && crt2;
            const GsGpu::Circuit &top = crt1 ? c1 : c2; // a lone circuit is composed as circuit 1
            const bool mmod = ((request.pmode >> 5) & 1u) != 0u, slbg = ((request.pmode >> 7) & 1u) != 0u;
            const float alp = static_cast<float>((request.pmode >> 8) & 0xFFu) / 255.0f;
            const float modeAlpha = both ? (mmod ? alp : -1.0f) : 1.0f;
            uint32_t width = 0, height = 0;
            if (!m_gpu->compose(top, both ? &c2 : nullptr, static_cast<uint32_t>(request.bgcolor), modeAlpha,
                                both && slbg, g_gsGpuPresentWidth.load(std::memory_order_relaxed),
                                g_gsGpuPresentHeight.load(std::memory_order_relaxed), frame.pixels, width, height))
            {
                reportFailure();
                return (m_composeWhy = "GPU compose failed"), false;
            }
            frame.width = width;
            frame.height = height;
            frame.rowPixels = width;
            frame.displayFbp = frame.sourceFbp = (crt1 ? t1 : t2)->block / 32u;
            return true;
        }

        // Settings > Internal resolution, between frames: the targets carry
        // what local memory lacks, so it goes there, and they are rebuilt at
        // the new size from memory as they are drawn again.
        void applyScale()
        {
            const uint32_t requested =
                std::clamp<uint32_t>(g_gsGpuScaleRequest.load(std::memory_order_relaxed), 1u, 8u);
            if (g_gsGpuScaleRequest.load(std::memory_order_relaxed) == 0u || requested == m_gpu->scale())
                return;
            flushBatch();
            resolveRange(0u, kLocalMemoryBytes);
            m_gpu->resetTargets();
            m_targets.clear();
            m_gpu->setScale(requested);
            std::cerr << "[gs:vk] internal resolution x" << requested << std::endl;
        }

        // ------------------------------------------------------- reporting

        void reportFailure()
        {
            if (m_failureReported)
                return;
            m_failureReported = true;
            std::cerr << "[gs:vk] Vulkan renderer failed: " << m_gpu->error()
                      << " - the picture will be wrong; switch F2 > Display > Renderer back to OpenGL" << std::endl;
        }

        void reportStats(double readbackMs, double composeMs)
        {
            // PS2X_VK_STATS=1: every 300 frames; a larger value: every that many.
            static const uint64_t s_every = []() -> uint64_t
            {
                const char *env = std::getenv("PS2X_VK_STATS");
                if (env == nullptr)
                    return 0u;
                const long n = std::atol(env);
                return n > 1 ? static_cast<uint64_t>(n) : 300u;
            }();
            ++m_presents;
            m_readbackMs += readbackMs;
            m_composeMs += composeMs;
            if (s_every == 0u || m_presents % s_every != 0u)
                return;
            const GsGpu::Stats gpu = m_gpu->takeStats();
            std::fprintf(stderr,
                         "[gs:vk] stats: %llu draws (%llu from targets, %llu tree-fix), %llu loads, %llu resolves, %llu transfers, %llu CLUT loads, "
                         "%llu readbacks, %llu submits, %llu passes, %llu barriers, %llu render passes; per frame %.2f ms GPU+readback, %.2f ms CPU compose, "
                         "%zu targets\n",
                         (unsigned long long)m_statDraws, (unsigned long long)m_statRtTextures, (unsigned long long)m_statAlphaSplits,
                         (unsigned long long)m_statLoads,
                         (unsigned long long)m_statResolves, (unsigned long long)m_statTransfers,
                         (unsigned long long)m_statCluts, (unsigned long long)m_statReadbacks,
                         (unsigned long long)gpu.flushes, (unsigned long long)gpu.passes,
                         (unsigned long long)gpu.barriers, (unsigned long long)gpu.renderPasses, m_readbackMs / double(s_every),
                         m_composeMs / double(s_every), m_targets.size());
            m_statDraws = m_statRtTextures = m_statAlphaSplits = m_statLoads = m_statResolves = m_statTransfers = m_statCluts = m_statReadbacks = 0;
            m_readbackMs = m_composeMs = 0.0;
            if (m_repl.active())
            {
                const gsrepl::Matcher::Stats r = m_repl.takeStats();
                std::fprintf(stderr,
                             "[gs:vk] texture pack: %llu lookups, %llu hits, %llu misses, %llu loaded, %llu hashed, "
                             "%llu draws replaced\n",
                             (unsigned long long)r.draws, (unsigned long long)r.hits, (unsigned long long)r.misses,
                             (unsigned long long)r.loaded, (unsigned long long)r.hashed,
                             (unsigned long long)m_statReplDraws);
                m_statReplDraws = 0;
            }
        }

        std::unique_ptr<Context> m_vk;
        std::unique_ptr<GsGpu> m_gpu;
        std::mutex m_mutex;
        GSCpuBackend m_cpu; // presentation, local->host, CPU reads and writes
        uint8_t *m_vram = nullptr;
        bool m_mirrorStale = false;
        gsrepl::Matcher m_repl;
        bool m_uploadMirrored = false; // the transfer in progress also goes to the CPU copy
        uint64_t m_statReplDraws = 0; // the GPU has changed memory since the last readback

        std::vector<std::unique_ptr<Target>> m_targets;
        uint64_t m_drawSeq = 0;
        std::vector<Vertex> m_vertices;
        GSDrawState m_key, m_keyState;
        uint32_t m_keyClutSlot = 0;
        bool m_haveKey = false;
        bool m_inFlush = false;

        uint32_t m_currentClutSlot = 0, m_clutNextSlot = 1;
        uint32_t m_clutCbp[2] = {};

        static constexpr size_t kPendingLimit = 2u * 1024u * 1024u;
        std::vector<uint8_t> m_pending;
        uint32_t m_pendingFirst = 0, m_pendingPixels = 0, m_pendingBegin = 0, m_pendingEnd = 0;
        GSTransferCommand m_transfer;
        GSTransferSnapshot m_transferState;
        bool m_cpuTransfer = false;

        bool m_failureReported = false;
        const char *m_composeWhy = "ok", *m_composeWhyReported = "";
        uint64_t m_checked = 0;
        uint64_t m_presents = 0;
        uint64_t m_statDraws = 0, m_statLoads = 0, m_statResolves = 0, m_statTransfers = 0, m_statCluts = 0,
                 m_statReadbacks = 0, m_statRtTextures = 0, m_statAlphaSplits = 0;
        double m_readbackMs = 0.0, m_composeMs = 0.0;
    };

    std::unique_ptr<GSRasterBackend> makeBackend(std::string &error)
    {
        std::unique_ptr<Context> vk = Context::create(error);
        if (!vk)
            return nullptr;
        if (!vk->float64())
        {
            // loadDepth and resolve convert depth through doubles.
            error = "the device lacks 64-bit floats in shaders (shaderFloat64)";
            return nullptr;
        }
        auto gpu = std::make_unique<GsGpu>(*vk);
        if (!gpu->ok())
        {
            error = gpu->error();
            return nullptr;
        }
        std::snprintf(g_gsVulkanInfo, sizeof(g_gsVulkanInfo), "%s", vk->deviceName().c_str());
        g_gsVulkanActive.store(true, std::memory_order_relaxed);
        // Auto internal resolution caps itself on mobile GPUs by this name.
        std::snprintf(g_gsGpuInfo, sizeof(g_gsGpuInfo), "Vulkan on %s", vk->deviceName().c_str());
        ps2HostSettingsGpuIdentified();
        if (const char *env = std::getenv("PS2X_GS_SCALE")) // tests: wins over the setting, as in the GL renderer
            g_gsGpuScaleRequest.store(static_cast<uint32_t>(std::atoi(env)), std::memory_order_relaxed);
        const uint32_t scale = std::clamp<uint32_t>(g_gsGpuScaleRequest.load(std::memory_order_relaxed), 1u, 8u);
        gpu->setScale(scale);
        std::cerr << "[gs:vk] Vulkan renderer on " << vk->deviceName() << " (experimental), internal resolution x"
                  << scale << std::endl;
        return std::make_unique<Backend>(std::move(vk), std::move(gpu));
    }
}

#else

namespace gsvk
{
    std::unique_ptr<GSRasterBackend> makeBackend(std::string &error)
    {
        error = "this build has no Vulkan renderer";
        return nullptr;
    }
}

#endif
