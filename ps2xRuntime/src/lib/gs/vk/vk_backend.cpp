#include "runtime/gs/gs_post_passes.h"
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
#include "runtime/gs/gpu/gs_buddy_allocator.h"
#include "runtime/gs/gs_texture_matcher.h"
#include "runtime/gs/ps2_gs_memory.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "runtime/gs/gpu/gs_alpha_range.h"
#include <iostream>
#include <mutex>
#include <unordered_map>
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

        bool isIndexed(uint32_t psm)
        {
            return psm == PSM_T8 || psm == PSM_T4 || psm == PSM_T8H || psm == PSM_T4HL || psm == PSM_T4HH;
        }

        // The 256-byte blocks a rectangle touches, and whether an image fills
        // those it touches: Renderer::rectBlocks and uploadFillsBlocks.
        bool rectBlocks(uint8_t psm, uint32_t bp, uint32_t bufferWidth, uint32_t x0, uint32_t y0, uint32_t w,
                        uint32_t h, std::vector<uint32_t> &out)
        {
            uint32_t bw = 8u, bh = 8u;
            switch (psm & 0x3Fu)
            {
            case PSM_CT32: case PSM_CT24: case 0x30u: case 0x31u: case PSM_T8H: case PSM_T4HL: case PSM_T4HH: break;
            case PSM_CT16: case PSM_CT16S: case PSM_Z16: case PSM_Z16S: bw = 16u; break;
            case PSM_T8: bw = 16u; bh = 16u; break;
            case PSM_T4: bw = 32u; bh = 16u; break;
            default: return false;
            }
            out.clear();
            for (uint32_t y = y0 - y0 % bh; y < y0 + h; y += bh)
                for (uint32_t x = x0 - x0 % bw; x < x0 + w; x += bw)
                    out.push_back((GSMem::PixelByteAddress(psm, bp, bufferWidth, x, y) >> 8) & 16383u);
            return !out.empty();
        }

        bool fillsBlocks(const GSTransferCommand &transfer)
        {
            uint32_t bw = 0, bh = 0;
            switch (transfer.bitbltbuf.dpsm & 0x3Fu)
            {
            case PSM_CT32: bw = 8u; bh = 8u; break;
            case PSM_CT16: case PSM_CT16S: bw = 16u; bh = 8u; break;
            case PSM_T8: bw = 16u; bh = 16u; break;
            case PSM_T4: bw = 32u; bh = 16u; break;
            default: return false; // some write only part of each word
            }
            return transfer.trxpos.dsax % bw == 0u && transfer.trxreg.rrw % bw == 0u &&
                   transfer.trxpos.dsay % bh == 0u && transfer.trxreg.rrh % bh == 0u;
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
            m_texelRoom.grow(gsgpu::BuddyAllocator::orderOf(m_gpu->texelCount() / kTexelUnit));
            resetClutPool();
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
            bothCurrent();
            m_mirrorStale = false;
        }

        void Reset() override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            flushBatch();
            m_cpu.Reset();
            resetClutPool();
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
            submitRun(batch.state, batch.vertices.data(), batch.vertexCount, 1u, true);
        }

        void SubmitDraw(const GSPrimitiveBatch &batch, bool stateChanged) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            submitRun(batch.state, batch.vertices.data(), batch.vertexCount, 1u, stateChanged);
        }

        void SubmitDrawRun(const GSDrawState &state, uint8_t vertexCount, const GSVertex *vertices,
                           uint32_t primitiveCount, bool stateChanged) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            submitRun(state, vertices, vertexCount, primitiveCount, stateChanged);
        }

        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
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

        void TransferImage(const GSTransferCommand &command, const uint8_t *data, uint32_t sizeBytes,
                           uint64_t hash) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            if (transferWhole(command, data, sizeBytes, hash))
                return;
            beginTransfer(command);
            uploadImage(data, sizeBytes);
        }

        void SubmitIndexedTriangles(const GSDrawState &state, const GSVertex *vertices, uint32_t vertexCount,
                                    const uint16_t *indices, uint32_t triangleCount, bool stateChanged) override
        {
            if (vertexCount == 0u || triangleCount == 0u)
                return;
            std::lock_guard<std::mutex> lock(m_mutex);
            flushUpload();
            openForRun(state, stateChanged);
            roomFor(state, vertexCount);
            const size_t base = m_vertices.size();
            indexInOrder(base, true); // sprites and such before it
            appendCorners(state, vertices, vertexCount, m_gpu->scale(), m_vertices);
            const size_t first = m_indices.size(), count = size_t(triangleCount) * 3u;
            m_indices.resize(first + count);
            for (size_t i = 0; i < count; ++i)
                m_indices[first + i] = static_cast<uint16_t>(indices[i] + base);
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
                syncVram(0u, kLocalMemoryBytes);
                checkTargets();
            }
            // On the GPU at the internal resolution where the display reads
            // buffers the GPU drew; otherwise (movies, some cutscenes) from
            // local memory on the CPU, as the GL renderer does.
            PresentationFrame frame;
            m_composeWhy = "ok";
            // The rows come a present later, or with the poll before it: nobody
            // waits for the GPU here (PS2X_GS_GPU_SYNC_PRESENT=1: does).
            static const bool s_wait = std::getenv("PS2X_GS_GPU_SYNC_PRESENT") != nullptr;
            const bool composed = composeOnGpu(request);
            if (composed)
                takeFrame(frame, s_wait);
            else
                m_gpu->dropFrames(); // older than what the CPU composes now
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

        bool PollPresentation(PresentationFrame &out) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            PresentationFrame frame;
            takeFrame(frame, false);
            if (frame.unchanged)
                return false;
            out = std::move(frame);
            return true;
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

        struct DecodedTexture
        {
            uint32_t place = 0; // in units of kTexelUnit texels
            uint8_t order = 0;
            uint64_t lastUse = 0; // m_presents
            uint8_t alphaLow = 0, alphaHigh = 255;
        };
        static constexpr uint32_t kTexelUnit = 64u;

        struct ClutSlot
        {
            std::array<uint16_t, 512> entries{};
            uint64_t hash = 0;
            uint64_t usedIn = 0; // the submission that last reads it
            bool keyed = false;  // entries are what the slot holds (not loaded on the GPU)
            bool onGpu = false;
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
            uint32_t begin = 0, end = 0;
            rowsToBytes(target, y0, std::min(y0 + rows, target.height) - 1u, begin, end);
            syncVram(begin, end);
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
                uint32_t begin = 0, end = 0;
                rowsToBytes(target, y0, y0 + rows - 1u, begin, end);
                syncVram(begin, end);
                m_gpu->resolveRows(*target.gpu, target.block, target.bw, target.psm, y0, rows);
                gpuWrote(begin, end, {2u, target.block, target.bw, target.psm, y0, rows});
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
            if (!m_inFlush && batchTouches(beginByte, endByte))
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
            if (target.gpuDirty() && y0 <= target.dirtyY1 && target.dirtyY0 <= y1)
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
                    // Only drawn rows of it that lie in this memory matter: a
                    // target's extent can overlap here while its drawn rows are
                    // elsewhere (LCS's display buffer grows into the depth buffer
                    // below it: ~110 full-buffer resolves a picture otherwise).
                    uint32_t y0 = 0, y1 = 0;
                    if (bytesToRows(*other, begin, end, y0, y1) && y0 <= other->dirtyY1 && other->dirtyY0 <= y1)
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
                syncVram(0u, kLocalMemoryBytes);
                if (!m_gpu->downloadVram(m_vram))
                    reportFailure();
                m_mirrorStale = false;
                bothCurrent();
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
            if (beginByte == 0u && endByte == kLocalMemoryBytes)
                bothCurrent();
            vramWroteRange(beginByte, endByte);
            m_repl.pagesWritten(beginByte, endByte, false);
        }

        // ------------------------------------------------------- draws

        // A batch this state's primitives can go to.
        void openBatch(const GSDrawState &state)
        {
            const GSDrawState key = batchKey(state);
            const bool indexed = state.prim.tme && isIndexed(state.context.tex0.psm);
            if (m_haveKey && !(key == m_key && (!indexed || m_keyClutSlot == m_currentClutSlot)))
                flushBatch();
            if (!m_haveKey)
            {
                m_key = key;
                m_keyState = state;
                m_keyClutSlot = m_currentClutSlot;
                m_keyIndexed = indexed;
                m_haveKey = true;
                m_batchRangesKnown = false;
            }
        }

        // stateChanged false: the state is that of the call before.
        void submitRun(const GSDrawState &state, const GSVertex *vertices, uint8_t vertexCount, uint32_t count,
                       bool stateChanged)
        {
            const GSPrimType type = state.prim.type;
            if (type == GS_PRIM_POINT || type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP)
            {
                for (uint32_t i = 0; i < count; ++i)
                    submitPrimitive(state, vertices + size_t(i) * vertexCount, vertexCount);
                m_openedByRun = false;
                return;
            }
            openForRun(state, stateChanged);
            roomFor(state, count * 6u);
            const size_t first = m_vertices.size();
            if (type != GS_PRIM_SPRITE && vertexCount == 3u && state.prim.iip)
                appendCorners(state, vertices, size_t(count) * 3u, m_gpu->scale(), m_vertices);
            else
                for (uint32_t i = 0; i < count; ++i)
                    appendPrimitive(state, vertices + size_t(i) * vertexCount, vertexCount, m_gpu->scale(), m_vertices);
            indexInOrder(first, false);
        }

        void openForRun(const GSDrawState &state, bool stateChanged)
        {
            // Same state, same batch still open, same palette.
            if (stateChanged || !m_openedByRun || !m_haveKey || m_keyClutSlot != m_currentClutSlot)
                openBatch(state);
            m_openedByRun = true;
        }

        // Indices have 16 bits.
        void roomFor(const GSDrawState &state, size_t vertices)
        {
            if (m_vertices.size() + vertices <= 65536u)
                return;
            flushBatch();
            openBatch(state);
        }

        // An indexed batch names every vertex: those from `first` in order, or
        // (starting) all before it.
        void indexInOrder(size_t first, bool starting)
        {
            if (starting ? !m_indices.empty() : m_indices.empty())
                return;
            for (size_t i = starting ? 0u : first, end = starting ? first : m_vertices.size(); i < end; ++i)
                m_indices.push_back(static_cast<uint16_t>(i));
        }

        // Does the batch being collected draw to, test against or sample
        // local memory [begin, end)?
        bool batchTouches(uint32_t begin, uint32_t end)
        {
            if (!m_haveKey || m_vertices.empty())
                return false;
            if (!m_batchRangesKnown)
            {
                m_batchRangesKnown = true;
                const GSDrawState &state = m_keyState;
                const GSContext &ctx = state.context;
                const uint32_t rows = static_cast<uint32_t>(std::max<int32_t>(ctx.scissor.y1, 0)) + 1u;
                bufferRange(ctx.frame.fbp * 32u, ctx.frame.fbw, rows, ctx.frame.psm, m_batchRanges[0][0],
                            m_batchRanges[0][1]);
                const bool depth = ((ctx.test >> 17) & 3u) != 1u || !ctx.zbuf.zmask;
                m_batchRanges[1][0] = m_batchRanges[1][1] = 0u;
                if (depth)
                    bufferRange(ctx.zbuf.zbp * 32u, ctx.frame.fbw, rows, ctx.zbuf.psm, m_batchRanges[1][0],
                                m_batchRanges[1][1]);
                m_batchRanges[2][0] = m_batchRanges[2][1] = 0u;
                if (state.prim.tme)
                {
                    uint32_t high = std::max<uint32_t>(state.textureHeight, 1u);
                    if (((ctx.clamp >> 2) & 3u) >= 2u) // region modes reach past the texture
                        high = std::max(high, static_cast<uint32_t>(
                                                  ((ctx.clamp >> 24) & 0x3FFu) | ((ctx.clamp >> 34) & 0x3FFu)) + 1u);
                    vramRange(ctx.tex0.tbp0, ctx.tex0.tbw, high, ctx.tex0.psm, m_batchRanges[2][0],
                              m_batchRanges[2][1]);
                }
            }
            for (const auto &range : m_batchRanges)
                if (range[0] < end && begin < range[1])
                    return true;
            return false;
        }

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
            openBatch(state);
            roomFor(state, 6u);
            const size_t first = m_vertices.size();
            appendPrimitive(state, vertices, vertexCount, m_gpu->scale(), m_vertices);
            indexInOrder(first, false);
        }

        // The state a draw needs given what its pixels' alpha can be: three in
        // four of LCS's alpha-tested, blended draws are solid through and
        // through, and a GPU draws those far faster when told. As the GL
        // renderer's runs (Renderer::appendToRun). False: nothing of it shows.
        bool simplify(const GSDrawState &state, DrawSetup &setup, uint32_t texLow, uint32_t texHigh)
        {
            static const bool s_on = std::getenv("PS2X_VK_SIMPLIFY") == nullptr || std::atoi(std::getenv("PS2X_VK_SIMPLIFY")) != 0;
            const GSContext &ctx = state.context;
            const bool tested = (ctx.test & 1u) != 0u;
            if (!s_on || (!tested && !state.prim.abe))
                return true;
            uint32_t low = 255u, high = 0u;
            for (const Vertex &v : m_vertices)
            {
                low = std::min(low, v.rgba >> 24);
                high = std::max(high, v.rgba >> 24);
            }
            if (state.prim.tme && ctx.tex0.tcc)
            {
                // As the draw shader works out a pixel's alpha.
                if (ctx.tex0.tfx == 0u)
                {
                    low = std::min(texLow * low / 128u, 255u);
                    high = std::min(texHigh * high / 128u, 255u);
                }
                else if (ctx.tex0.tfx == 2u)
                {
                    low = std::min(texLow + low, 255u);
                    high = std::min(texHigh + high, 255u);
                }
                else
                {
                    low = texLow;
                    high = texHigh;
                }
            }
            if (tested)
            {
                const uint32_t afail = static_cast<uint32_t>(ctx.test >> 12) & 3u;
                const int result = gsgpu::alphaTestRange(static_cast<uint32_t>(ctx.test >> 1) & 7u,
                                                         static_cast<uint32_t>(ctx.test >> 4) & 0xFFu, low, high);
                if (result == 0 && (afail == 0u || afail == 2u))
                    return false;
                if (result == 1 || (result == 0 && afail == 1u))
                {
                    setup.params.flags1[0] = 0;
                    if (result == 0 && setup.alphaSplit != 0u)
                        setup.pipeline.depthWrite = false; // colour only
                    setup.alphaSplit = 0u;
                }
            }
            if (state.prim.abe)
            {
                const uint32_t a = ctx.alpha & 3u, b = (ctx.alpha >> 2) & 3u, c = (ctx.alpha >> 4) & 3u, d = (ctx.alpha >> 6) & 3u;
                const uint32_t fix = static_cast<uint32_t>(ctx.alpha >> 32) & 0xFFu;
                // A factor of 1: (A - B) + D, which is the source for A = Cs, B = D.
                if ((c == 0u ? low == 128u && high == 128u : c >= 2u && fix == 128u) && a == 0u && b == d)
                {
                    setup.pipeline.blend = false;
                    setup.params.flags2[0] = 0;
                }
            }
            return true;
        }

        void clearBatch()
        {
            m_vertices.clear();
            m_indices.clear();
        }

        void flushBatch()
        {
            if (m_vertices.empty() || m_inFlush)
            {
                if (!m_inFlush)
                {
                    clearBatch();
                    m_haveKey = false;
                }
                return;
            }
            const GSDrawState &state = m_keyState;
            const GSContext &ctx = state.context;
            const uint32_t ztst = static_cast<uint32_t>((ctx.test >> 17) & 3u);
            if (ztst == 0u || gsSkipPostPass(state)) // ZTST NEVER draws nothing
            {
                clearBatch();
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
            // The last row touched, as the GL renderer's lastRow: the first sample
            // is half a target pixel down. A row too many reaches the memory after
            // the target: LCS keeps its palettes after a 224-row depth buffer.
            const int32_t batchY1 =
                static_cast<int32_t>(std::ceil(maxY - 0.5f / static_cast<float>(m_gpu->scale()) - 1.0f / 1024.0f)) - 1;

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
            uint32_t texLow = 0u, texHigh = 255u; // the texture's alpha, if known
            if (state.prim.tme)
            {
                static const bool s_vramTextures = std::getenv("PS2X_GS_GPU_NO_RT_TEXTURE") != nullptr;
                if (!s_vramTextures)
                    source = textureSourceTarget(state, ctx, color, setup.readsTarget);
                if (source == nullptr && m_repl.active())
                {
                    m_repl.uploadLoaded();
                    replacement = m_repl.lookup(state, m_contentOf);
                }
                if (source != nullptr)
                    setup.params.flags3[3] = static_cast<int32_t>(m_gpu->scale());
                else if (replacement != 0u)
                {
                    // Sampled from the pack's image, not local memory; the
                    // game's filter and wrap modes (region modes never match).
                    setup.params.flags3[2] = 1;
                    std::tie(texLow, texHigh) = m_gpu->replacementAlpha(replacement);
                    replSampler = (state.linearFilter ? 4u : 0u) | ((ctx.clamp & 3u) == 1u ? 2u : 0u) |
                                  (((ctx.clamp >> 2) & 3u) == 1u ? 1u : 0u);
                }
                else
                {
                    uint32_t begin = 0, end = 0;
                    bufferRange(ctx.tex0.tbp0, ctx.tex0.tbw, state.textureHeight, ctx.tex0.psm, begin, end);
                    resolveRange(begin, end);
                    if (const DecodedTexture *decoded = decodedTexture(state))
                    {
                        setup.decoded = true;
                        texLow = decoded->alphaLow;
                        texHigh = decoded->alphaHigh;
                        setup.params.flags3[2] = 2;
                        setup.params.clut[1] = static_cast<int32_t>(decoded->place * kTexelUnit);
                    }
                    else
                    {
                        vramRange(setup.texBp, setup.texBw, setup.texH, setup.texPsm, begin, end);
                        syncVram(begin, end);
                        if (setup.indexed)
                            useClutSlot(m_keyClutSlot);
                        ++m_statVramTextures;
                    }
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
            if (simplify(state, setup, texLow, texHigh) && color.gpu != nullptr && (depth == nullptr || depth->gpu != nullptr) &&
                (source == nullptr || source->gpu != nullptr))
            {
                if (setup.alphaSplit == 2u && !m_indices.empty())
                {
                    m_written.resize(m_indices.size());
                    for (size_t i = 0; i < m_indices.size(); ++i)
                        m_written[i] = m_vertices[m_indices[i]];
                    m_vertices.swap(m_written);
                    m_indices.clear();
                }
                m_gpu->draw(*color.gpu, depth ? depth->gpu : nullptr, setup, m_vertices.data(), m_vertices.size(),
                            source ? source->gpu : nullptr, replacement, replSampler, m_indices.data(), m_indices.size());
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
            clearBatch();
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

        void resetClutPool()
        {
            // Slot 0 is the palette after a reset: zeros.
            m_cluts.assign(GsGpu::kClutSlots, ClutSlot{});
            m_clutByHash.clear();
            m_clutTrusted.fill(true);
            m_clutUntrusted = 0u;
            m_clutNextSlot = 1u;
            m_currentClutSlot = 0u;
            m_lastClutValid = false;
            m_cluts[0].hash = XXH3_64bits(m_cluts[0].entries.data(), 1024u);
            m_cluts[0].keyed = true;
            m_clutByHash[m_cluts[0].hash] = 0u;
        }

        // Round robin; nothing recorded or collected may still want it.
        uint32_t newClutSlot()
        {
            const uint32_t slot = m_clutNextSlot;
            m_clutNextSlot = m_clutNextSlot + 1u < GsGpu::kClutSlots ? m_clutNextSlot + 1u : 1u;
            if (m_haveKey && m_keyIndexed && m_keyClutSlot == slot)
                flushBatch();
            if (m_cluts[slot].usedIn >= m_gpu->submissionId())
                m_gpu->submit();
            if (m_cluts[slot].keyed)
                m_clutByHash.erase(m_cluts[slot].hash);
            m_cluts[slot] = ClutSlot{};
            return slot;
        }

        // A pass being recorded reads the slot on the GPU: few do, the
        // decoded textures have their colours already.
        void useClutSlot(uint32_t slot)
        {
            ClutSlot &clut = m_cluts[slot];
            if (!clut.onGpu)
            {
                m_gpu->uploadClut(slot, clut.entries.data());
                clut.onGpu = true;
            }
            clut.usedIn = m_gpu->submissionId() + 1u; // the pass may start the next one
        }

        // ------------------------------------------------------- two copies of local memory
        // The game's uploads go to the CPU copy only. The GPU's gets a block
        // when a pass there needs it (syncVram), which most never do: draws
        // sample textures decoded from the CPU copy. A block the GPU wrote is
        // stale in the CPU copy until a readback or an upload that fills it.
        // Never both ways at once: every GPU write syncs its range first.

        void bothCurrent()
        {
            m_unsent.fill(0u);
            m_cpuStale.fill(0u);
            m_anyUnsent = false;
            ++m_writeSeq;
            m_blockSeq.fill(m_writeSeq);
        }

        bool blocksCurrent(const std::vector<uint32_t> &blocks) const
        {
            for (const uint32_t block : blocks)
                if ((m_cpuStale[block >> 6] >> (block & 63u)) & 1u)
                    return false;
            return true;
        }

        // For a write or a palette that needs the CPU copy: reads local memory
        // back if some of it is stale. Without that an image that does not fill
        // its blocks (every palette) would go through the GPU for good, and
        // leave them stale again each time. It waits for the GPU, so not often.
        bool makeCurrent(const std::vector<uint32_t> &blocks)
        {
            if (blocksCurrent(blocks))
                return true;
            // PS2X_VK_STALE=1 (debug): what is wanted, and who wrote it last.
            static const bool s_say = std::getenv("PS2X_VK_STALE") != nullptr;
            if (s_say && m_presents % 60u == 0u && m_staleSaid < 12u)
            {
                ++m_staleSaid;
                for (const uint32_t block : blocks)
                    if ((m_cpuStale[block >> 6] >> (block & 63u)) & 1u)
                    {
                        std::fprintf(stderr, "[gs:vk:stale] frame %llu wants %zu blocks from 0x%x, 0x%x is stale:", (unsigned long long)m_presents,
                                     blocks.size(), blocks.front(), block);
                        for (size_t i = 0; i < m_gpuWrites.size(); ++i)
                            if (const auto &w = m_gpuWrites[(m_gpuWriteNext - 1u - i) % m_gpuWrites.size()]; w[0] <= block && block < w[1])
                            {
                                std::fprintf(stderr, " by %u (0 upload, 1 copy, 2 resolve) of 0x%x..0x%x: target 0x%x bw %u psm 0x%x rows %u+%u\n", w[2], w[0], w[1], w[3],
                                             w[4], w[5], w[6], w[7]);
                                break;
                            }
                        std::fprintf(stderr, "\n");
                        break;
                    }
            }
            else if (m_presents % 60u != 0u)
                m_staleSaid = 0u;
            if (m_repairs != 0u && m_presents - m_lastRepair < m_repairGap)
                return false;
            m_repairGap = m_repairs != 0u && m_presents - m_lastRepair < 4u * m_repairGap
                              ? std::min<uint64_t>(m_repairGap * 2u, 480u)
                              : 15u;
            m_lastRepair = m_presents;
            ++m_repairs;
            readbackVram();
            return blocksCurrent(blocks);
        }

        uint64_t writtenSince(const std::vector<uint32_t> &blocks) const
        {
            uint64_t seq = 0;
            for (const uint32_t block : blocks)
                seq = std::max(seq, m_blockSeq[block]);
            return seq;
        }

        void cpuWrote(const std::vector<uint32_t> &blocks)
        {
            ++m_writeSeq;
            for (const uint32_t block : blocks)
            {
                m_unsent[block >> 6] |= uint64_t{1} << (block & 63u);
                m_cpuStale[block >> 6] &= ~(uint64_t{1} << (block & 63u));
                m_blockSeq[block] = m_writeSeq;
            }
            m_anyUnsent = true;
        }

        void gpuWrote(uint32_t beginByte, uint32_t endByte, const std::array<uint32_t, 6> &by = {})
        {
            m_gpuWrites[m_gpuWriteNext++ % m_gpuWrites.size()] = {beginByte / 256u, (endByte + 255u) / 256u, by[0], by[1], by[2], by[3], by[4], by[5]};
            m_mirrorStale = true;
            ++m_writeSeq;
            for (uint32_t block = beginByte / 256u; block < 16384u && block * 256u < endByte; ++block)
            {
                m_cpuStale[block >> 6] |= uint64_t{1} << (block & 63u);
                m_blockSeq[block] = m_writeSeq;
            }
            m_repl.pagesWritten(beginByte, endByte, true);
        }

        void gpuWroteBlocks(const std::vector<uint32_t> &blocks)
        {
            m_mirrorStale = true;
            ++m_writeSeq;
            for (const uint32_t block : blocks)
            {
                m_cpuStale[block >> 6] |= uint64_t{1} << (block & 63u);
                m_blockSeq[block] = m_writeSeq;
            }
        }

        void syncVram(uint32_t beginByte, uint32_t endByte)
        {
            if (!m_anyUnsent || beginByte >= endByte)
                return;
            m_runs.clear();
            const uint32_t first = beginByte / 256u, last = std::min((endByte + 255u) / 256u, 16384u); // [first, last)
            bool left = false;
            for (uint32_t word = 0; word < 256u; ++word)
            {
                uint64_t bits = m_unsent[word];
                if (bits == 0u)
                    continue;
                if (word * 64u + 64u <= first || word * 64u >= last)
                {
                    left = true;
                    continue;
                }
                if (word * 64u < first)
                    bits &= ~uint64_t{0} << (first - word * 64u);
                if (word * 64u + 64u > last)
                    bits &= ~uint64_t{0} >> (word * 64u + 64u - last);
                m_unsent[word] &= ~bits;
                left = left || m_unsent[word] != 0u;
                for (; bits != 0u; bits &= bits - 1u)
                {
                    const uint32_t block = word * 64u + static_cast<uint32_t>(std::countr_zero(bits));
                    if (!m_runs.empty() && m_runs.back().first + m_runs.back().second == block)
                        ++m_runs.back().second;
                    else
                        m_runs.emplace_back(block, 1u);
                }
            }
            m_anyUnsent = left;
            if (!m_runs.empty())
                m_gpu->uploadBlocks(m_runs, m_vram);
        }

        bool dirtyTargetOverlaps(uint32_t beginByte, uint32_t endByte) const
        {
            for (const auto &target : m_targets)
            {
                if (!target->gpuDirty())
                    continue;
                uint32_t begin = 0, end = 0;
                rowsToBytes(*target, target->dirtyY0, target->dirtyY1, begin, end);
                if (begin < endByte && beginByte < end)
                    return true;
            }
            return false;
        }

        // batchTouches, less what it only samples.
        bool batchDraws(uint32_t begin, uint32_t end)
        {
            return batchTouches(begin, end) && ((m_batchRanges[0][0] < end && begin < m_batchRanges[0][1]) ||
                                                (m_batchRanges[1][0] < end && begin < m_batchRanges[1][1]));
        }

        // ------------------------------------------------------- decoded textures

        // The GL renderer's decodedTexture: a texture read from local memory,
        // decoded once and known by its contents (blocks, palette, format).
        // Null: the draw reads local memory on the GPU.
        // Names the bytes of a texture in the CPU copy of local memory: what its
        // blocks hold, in their order. 0: the CPU copy is not current there.
        uint64_t textureContent(const GSDrawState &state)
        {
            const GSTex0Reg &tex0 = state.context.tex0;
            const uint32_t width = state.textureWidth, height = state.textureHeight;
            const uint8_t psm = static_cast<uint8_t>(tex0.psm);
            const uint64_t place = static_cast<uint64_t>(tex0.tbp0) | (static_cast<uint64_t>(tex0.tbw) << 16) |
                                   (static_cast<uint64_t>(psm) << 24) | (static_cast<uint64_t>(width) << 32) |
                                   (static_cast<uint64_t>(height) << 48);
            if (m_textureBlocks.size() >= 8192u)
                m_textureBlocks.clear();
            const auto [blocks, isNew] = m_textureBlocks.try_emplace(place);
            if (isNew && !rectBlocks(psm, tex0.tbp0, tex0.tbw, 0u, 0u, width, height, blocks->second))
                blocks->second.clear();
            if (blocks->second.empty() || !blocksCurrent(blocks->second))
                return 0u;
            m_hashes.clear();
            for (const uint32_t block : blocks->second)
            {
                if (m_blockHashSeq[block] <= m_blockSeq[block])
                {
                    m_blockHash[block] = XXH3_64bits(m_vram + static_cast<size_t>(block) * 256u, 256u);
                    m_blockHashSeq[block] = m_writeSeq + 1u;
                }
                m_hashes.push_back(m_blockHash[block]);
            }
            return std::max<uint64_t>(XXH3_64bits(m_hashes.data(), m_hashes.size() * sizeof(uint64_t)), 1u);
        }

        const DecodedTexture *decodedTexture(const GSDrawState &state)
        {
            static const bool s_enabled = []()
            {
                const char *env = std::getenv("PS2X_GS_GPU_TEX_CACHE");
                return env == nullptr || std::atoi(env) != 0;
            }();
            if (!s_enabled || !m_vram)
                return nullptr;
            const GSContext &ctx = state.context;
            const GSTex0Reg &tex0 = ctx.tex0;
            const uint32_t width = state.textureWidth, height = state.textureHeight;
            if (width == 0u || height == 0u || static_cast<uint64_t>(width) * height > (1u << 20))
                return nullptr;
            // Region modes that reach past the texture read what is there.
            const uint64_t clamp = ctx.clamp;
            const auto inside = [](uint32_t mode, uint32_t lo, uint32_t hi, uint32_t size)
            { return mode == 2u ? hi < size : mode == 3u ? (lo | hi) < size : true; };
            if (!inside(static_cast<uint32_t>(clamp & 3u), static_cast<uint32_t>((clamp >> 4) & 0x3FFu),
                        static_cast<uint32_t>((clamp >> 14) & 0x3FFu), width) ||
                !inside(static_cast<uint32_t>((clamp >> 2) & 3u), static_cast<uint32_t>((clamp >> 24) & 0x3FFu),
                        static_cast<uint32_t>((clamp >> 34) & 0x3FFu), height))
                return nullptr;
            const uint8_t psm = static_cast<uint8_t>(tex0.psm);
            uint64_t clutKey = 0;
            if (isIndexed(psm))
            {
                if (!m_cluts[m_keyClutSlot].keyed || m_clutUntrusted != 0u)
                    return nullptr;
                clutKey = m_cluts[m_keyClutSlot].hash;
            }
            const uint64_t content = textureContent(state);
            if (content == 0u)
                return nullptr;
            const uint64_t params[6] = {
                (static_cast<uint64_t>(tex0.tbp0) << 32) | (static_cast<uint64_t>(tex0.tbw) << 16) | psm,
                (static_cast<uint64_t>(width) << 32) | height,
                (static_cast<uint64_t>(tex0.cpsm) << 32) | (static_cast<uint64_t>(tex0.csm) << 16) | tex0.csa,
                (static_cast<uint64_t>(state.texa.ta0) << 32) | (static_cast<uint64_t>(state.texa.ta1) << 16) |
                    (state.texa.aem ? 1u : 0u),
                clutKey, content};
            const uint64_t key = XXH3_64bits(params, sizeof(params));
            if (const auto found = m_decoded.find(key); found != m_decoded.end())
            {
                found->second.lastUse = m_presents;
                return &found->second;
            }
            DecodedTexture entry;
            entry.order = static_cast<uint8_t>(
                gsgpu::BuddyAllocator::orderOf((width * height + kTexelUnit - 1u) / kTexelUnit));
            entry.place = m_texelRoom.allocate(entry.order);
            if (entry.place == gsgpu::BuddyAllocator::kNone)
            {
                // The longest unused go, never this picture's: draws already
                // recorded for it sample them, and new texels are written
                // before all of those (GsGpu::uploadTexels).
                std::vector<std::pair<uint64_t, uint64_t>> byAge;
                for (const auto &old : m_decoded)
                    if (old.second.lastUse < m_presents)
                        byAge.emplace_back(old.second.lastUse, old.first);
                std::sort(byAge.begin(), byAge.end());
                const uint32_t enough = m_texelRoom.units() / 4u * 3u;
                for (const auto &old : byAge)
                {
                    if (m_texelRoom.used() <= enough &&
                        (entry.place = m_texelRoom.allocate(entry.order)) != gsgpu::BuddyAllocator::kNone)
                        break;
                    const auto it = m_decoded.find(old.second);
                    m_texelRoom.release(it->second.place, it->second.order);
                    m_decoded.erase(it);
                }
                if (entry.place == gsgpu::BuddyAllocator::kNone &&
                    (entry.place = m_texelRoom.allocate(entry.order)) == gsgpu::BuddyAllocator::kNone)
                    return nullptr;
            }
            m_texels.resize(static_cast<size_t>(width) * height);
            m_cpu.DecodeTexture(state, width, height, m_texels.data());
            uint32_t low = ~0u, high = 0u; // by their top byte, the alpha
            for (const uint32_t texel : m_texels)
            {
                low = std::min(low, texel);
                high = std::max(high, texel);
            }
            entry.alphaLow = static_cast<uint8_t>(low >> 24);
            entry.alphaHigh = static_cast<uint8_t>(high >> 24);
            m_gpu->uploadTexels(entry.place * kTexelUnit, m_texels.data(), width * height);
            entry.lastUse = m_presents;
            ++m_statDecodes;
            return &m_decoded.emplace(key, entry).first->second;
        }

        void loadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
        {
            const GSTex0Reg &given = tex0;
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
            {
                m_cpu.LoadClut(given, texclut); // its registers
                return;
            }
            uint32_t begin = 0, end = 0;
            const uint32_t sourceWidth = tex0.csm == 0u ? 1u : std::max<uint32_t>(texclut.cbw, 1u);
            const uint32_t sourceRows = tex0.csm == 0u ? 16u : static_cast<uint32_t>(texclut.cov) + 1u;
            bufferRange(tex0.cbp, sourceWidth, sourceRows, tex0.cpsm, begin, end);
            const uint32_t entryCount = fourBit ? 16u : 256u;
            const bool known = tex0.csm == 0u
                                   ? rectBlocks(tex0.cpsm, tex0.cbp, 1u, 0u, 0u, fourBit ? 8u : 16u,
                                                fourBit ? 2u : 16u, m_blocks)
                                   : rectBlocks(tex0.cpsm, tex0.cbp, sourceWidth, texclut.cou * 16u, texclut.cov,
                                                entryCount, 1u, m_blocks);
            // The same palette again, from memory nothing wrote since.
            const std::array<uint32_t, 8> key = {tex0.cbp, tex0.cpsm, tex0.csm, tex0.csa, fourBit ? 1u : 0u,
                                                 tex0.csm == 0u ? 0u : uint32_t(texclut.cbw),
                                                 tex0.csm == 0u ? 0u : uint32_t(texclut.cou),
                                                 tex0.csm == 0u ? 0u : uint32_t(texclut.cov)};
            if (known && m_lastClutValid && key == m_lastClut && writtenSince(m_blocks) <= m_lastClutSeq &&
                !dirtyTargetOverlaps(begin, end) && !batchDraws(begin, end))
            {
                m_cpu.ApplyClutRegisters(given);
                return;
            }
            // A batch that uses the palette decodes and hashes with the CPU
            // table when it is drawn.
            if (m_haveKey && m_keyIndexed)
                flushBatch();
            resolveRange(begin, end);
            if (known)
            {
                m_clutBlocks = m_blocks; // drawing reuses m_blocks
                makeCurrent(m_clutBlocks);
                m_blocks = m_clutBlocks;
            }
            m_cpu.LoadClut(given, texclut);
            m_repl.clutLoaded();
            m_lastClut = key;
            m_lastClutValid = known;
            m_lastClutSeq = m_writeSeq;
            ++m_statCluts;
            // The entries it writes, and whether the CPU table has them right:
            // where only the GPU has the palette's memory, it loads it itself.
            const bool current = known && blocksCurrent(m_blocks);
            const uint32_t base = (tex0.csa & (sixteenBit ? 0x1Fu : 0x0Fu)) << 4;
            const bool suffix = tex0.csm == 0u && !sixteenBit && !fourBit;
            if (!current || m_clutUntrusted != 0u)
                for (uint32_t entry = suffix ? base : 0u; entry < entryCount; ++entry)
                {
                    const uint32_t to = (suffix ? entry : base + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
                    for (uint32_t at = to; at < 512u; at += sixteenBit ? 512u : 256u)
                        if (m_clutTrusted[at] != current)
                        {
                            m_clutTrusted[at] = current;
                            m_clutUntrusted += current ? ~0u : 1u;
                        }
                }
            const auto &table = m_cpu.clutTable();
            if (m_clutUntrusted == 0u)
            {
                const uint64_t hash = XXH3_64bits(table.data(), 1024u);
                if (const auto it = m_clutByHash.find(hash); it != m_clutByHash.end())
                {
                    m_currentClutSlot = it->second;
                    return;
                }
                const uint32_t slot = newClutSlot();
                std::memcpy(m_cluts[slot].entries.data(), table.data(), 1024u);
                m_cluts[slot].hash = hash;
                m_cluts[slot].keyed = true;
                m_clutByHash[hash] = slot;
                m_currentClutSlot = slot;
                return;
            }
            const uint32_t from = m_currentClutSlot, slot = newClutSlot();
            useClutSlot(from);
            syncVram(begin, end);
            m_gpu->copyClutSlot(from, slot);
            m_gpu->clutLoad(tex0.cpsm, tex0.cbp, tex0.csm, tex0.csa, texclut.cbw, texclut.cou, texclut.cov, fourBit,
                            slot);
            m_cluts[slot].onGpu = true;
            m_cluts[slot].usedIn = m_gpu->submissionId() + 1u;
            m_currentClutSlot = slot;
            ++m_statGpuCluts;
        }

        // ------------------------------------------------------- transfers

        void beginTransfer(const GSTransferCommand &command)
        {
            if (command.direction != 0u)
                flushBatch();
            m_transfer = command;
            m_cpuTransfer = false;
            m_transferState = {};
            m_transferState.x = command.trxpos.dsax;
            m_transferState.y = command.trxpos.dsay;
            m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * command.trxreg.rrh;
            m_transferState.direction = command.direction;
            m_place = nullptr;
            if (command.direction == 0u)
            {
                m_cpu.BeginTransfer(command); // the CPU copy is written first (uploadImage)
                if (m_transferState.totalPixels != 0u)
                    m_place = &uploadPlace(command);
            }
            const auto &buf = command.bitbltbuf;
            if (command.direction == 2u)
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
                syncVram(srcBegin, srcEnd);
                syncVram(dstBegin, dstEnd);
                m_gpu->localToLocal(buf.sbp, buf.sbw, buf.spsm, command.trxpos.ssax, command.trxpos.ssay, buf.dbp,
                                    buf.dbw, buf.dpsm, command.trxpos.dsax, command.trxpos.dsay, rrw, rrh,
                                    command.trxpos.dir, overlap);
                gpuWrote(dstBegin, dstEnd, {1u, buf.dbp, buf.dbw, buf.dpsm, command.trxpos.dsay, rrh});
                vramWroteRange(dstBegin, dstEnd);
                m_transferState.copiedPixels = m_transferState.totalPixels;
                m_transferState.direction = 3u;
                ++m_statTransfers;
            }
            else if (command.direction == 0u && (m_transferState.totalPixels == 0u || command.trxreg.rrw == 0u))
            {
                m_transferState.direction = 3u;
            }
        }

        // Where an image goes, worked out once: the same places come again
        // thousands of times a frame.
        struct Place
        {
            std::vector<uint32_t> blocks;
            uint32_t begin = 0, end = 0;
            bool fills = false;
            uint64_t hash = 0, seq = 0; // the last whole image, and m_writeSeq then
        };

        Place &uploadPlace(const GSTransferCommand &command)
        {
            const auto &buf = command.bitbltbuf;
            const uint64_t where[2] = {uint64_t(buf.dbp) | uint64_t(buf.dbw) << 16 | uint64_t(buf.dpsm) << 24 |
                                           uint64_t(command.trxpos.dsax) << 32 | uint64_t(command.trxpos.dsay) << 48,
                                       uint64_t(command.trxreg.rrw) | uint64_t(command.trxreg.rrh) << 32};
            const uint64_t key = XXH3_64bits(where, sizeof(where));
            if (m_places.size() >= 16384u)
                m_places.clear();
            const auto [it, isNew] = m_places.try_emplace(key);
            Place &place = it->second;
            if (isNew)
            {
                bufferRange(buf.dbp, buf.dbw, static_cast<uint32_t>(command.trxpos.dsay) + command.trxreg.rrh,
                            buf.dpsm, place.begin, place.end);
                if (!rectBlocks(buf.dpsm, buf.dbp, buf.dbw, command.trxpos.dsax, command.trxpos.dsay,
                                command.trxreg.rrw, command.trxreg.rrh, place.blocks))
                    place.blocks.clear();
                place.fills = fillsBlocks(command);
            }
            return place;
        }

        // beginTransfer and uploadImage for an image that comes whole, as nearly
        // all do; nothing at all when it is there already.
        bool transferWhole(const GSTransferCommand &command, const uint8_t *data, uint32_t sizeBytes, uint64_t hash)
        {
            static const bool s_off = std::getenv("PS2X_GS_GPU_COMPUTE_TRANSFERS") != nullptr;
            const uint64_t bits = uint64_t(command.trxreg.rrw) * command.trxreg.rrh * bitsPerPixel(command.bitbltbuf.dpsm);
            if (s_off || !m_vram || command.direction != 0u || bits == 0u || bits != uint64_t(sizeBytes) * 8u)
                return false;
            Place &place = uploadPlace(command);
            if (place.blocks.empty())
                return false;
            if (hash == 0u)
                hash = XXH3_64bits(data, sizeBytes);
            if (place.hash == hash && writtenSince(place.blocks) <= place.seq && blocksCurrent(place.blocks) &&
                !dirtyTargetOverlaps(place.begin, place.end) && !batchDraws(place.begin, place.end))
                ++m_statRepeats;
            else
            {
                resolveRange(place.begin, place.end); // and the batch, if it reads or draws there
                vramWroteRange(place.begin, place.end);
                if ((!place.fills && !makeCurrent(place.blocks)) || !m_cpu.WriteWholeImage(command, data, sizeBytes))
                    return false;
                cpuWrote(place.blocks);
                if (place.fills)
                {
                    // What each block holds now, without reading it again: a
                    // piece of this image. (Bytes that came another way get
                    // another name; the names only have to tell them apart.)
                    const uint64_t shape[2] = {hash, uint64_t(command.bitbltbuf.dpsm) | uint64_t(command.trxreg.rrw) << 8 |
                                                         uint64_t(command.trxreg.rrh) << 32};
                    uint64_t name = XXH3_64bits(shape, sizeof(shape));
                    for (const uint32_t block : place.blocks)
                    {
                        m_blockHash[block] = name += 0x9E3779B97F4A7C15ull;
                        m_blockHashSeq[block] = m_writeSeq + 1u;
                    }
                }
                m_repl.pagesWritten(place.begin, place.end, false);
                place.hash = hash;
                place.seq = m_writeSeq;
                ++m_statTransfers;
            }
            m_transfer = command;
            m_cpuTransfer = false;
            m_transferState = {};
            m_transferState.direction = 3u; // done
            return true;
        }

        // To the CPU copy alone, where that is current or the image fills
        // every block it touches. False: the GPU has to merge it.
        bool uploadToMirror(const uint8_t *data, uint32_t sizeBytes, uint32_t pixels, uint32_t streamBytes)
        {
            static const bool s_off = std::getenv("PS2X_GS_GPU_COMPUTE_TRANSFERS") != nullptr;
            if (s_off || m_pendingPixels != 0u || !m_vram || m_place == nullptr || m_place->blocks.empty())
                return false;
            Place &place = *m_place;
            const bool whole = m_transferState.copiedPixels == 0u && pixels == m_transferState.totalPixels;
            uint64_t hash = 0;
            if (whole)
            {
                hash = XXH3_64bits(data, streamBytes);
                if (place.hash == hash && writtenSince(place.blocks) <= place.seq && blocksCurrent(place.blocks) &&
                    !dirtyTargetOverlaps(place.begin, place.end) && !batchDraws(place.begin, place.end))
                {
                    m_cpu.CompleteUploadUnchanged(); // it is there already
                    ++m_statRepeats;
                    return true;
                }
            }
            resolveRange(place.begin, place.end); // and the batch, if it reads or draws there
            vramWroteRange(place.begin, place.end);
            if (!(whole && place.fills) && !makeCurrent(place.blocks))
                return false;
            m_cpu.UploadImage(data, sizeBytes);
            cpuWrote(place.blocks);
            m_repl.pagesWritten(place.begin, place.end, false);
            place.hash = whole ? hash : 0u;
            place.seq = m_writeSeq;
            ++m_statTransfers;
            return true;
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
            if (uploadToMirror(data, sizeBytes, pixels, streamBytes))
            {
                advanceTransfer(pixels);
                return;
            }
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
            m_cpu.UploadImage(data, sizeBytes); // for hashing: the pages stay stale
            m_pending.insert(m_pending.end(), data, data + streamBytes);
            m_pendingPixels += pixels;
            if (m_pending.size() >= kPendingLimit)
                flushUpload();
            advanceTransfer(pixels);
        }

        void advanceTransfer(uint32_t pixels)
        {
            m_transferState.copiedPixels += pixels;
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
            syncVram(m_pendingBegin, m_pendingEnd);
            m_gpu->hostToLocal(buf.dbp, buf.dbw, buf.dpsm, m_transfer.trxpos.dsax, m_transfer.trxpos.dsay,
                               m_transfer.trxreg.rrw, m_pendingFirst, m_pendingPixels, m_pending.data(),
                               m_pending.size());
            if (m_place != nullptr && !m_place->blocks.empty())
                gpuWroteBlocks(m_place->blocks); // the range has its neighbours too
            else
                gpuWrote(m_pendingBegin, m_pendingEnd);
            m_repl.pagesWritten(m_pendingBegin, m_pendingEnd, false); // the matcher takes mixed pages: a miss at worst
            ++m_statTransfers;
            ++m_statGpuTransfers;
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
        bool composeOnGpu(const GSPresentationRequest &request)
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
            if (!m_gpu->compose(top, both ? &c2 : nullptr, static_cast<uint32_t>(request.bgcolor), modeAlpha,
                                both && slbg, g_gsGpuPresentWidth.load(std::memory_order_relaxed),
                                g_gsGpuPresentHeight.load(std::memory_order_relaxed), request.vsyncTick))
            {
                reportFailure();
                return (m_composeWhy = "GPU compose failed"), false;
            }
            m_shownFbp = (crt1 ? t1 : t2)->block / 32u;
            return true;
        }

        void takeFrame(PresentationFrame &frame, bool wait)
        {
            GsGpu::Display display;
            display.pixels = gsTakeFrameBuffer();
            frame.unchanged = !m_gpu->takeFrame(display, wait);
            frame.pixels = std::move(display.pixels);
            if (frame.unchanged || display.glTexture != 0u)
                gsRecycleFrameBuffer(std::move(frame.pixels)), frame.pixels.clear();
            frame.width = display.width;
            frame.height = display.height;
            frame.glTexture = display.glTexture;
            frame.glWidth = display.glWidth;
            frame.glHeight = display.glHeight;
            frame.vsyncTick = display.tick;
            frame.rowPixels = frame.width;
            frame.displayFbp = frame.sourceFbp = m_shownFbp;
            if (!m_gpu->ok())
                reportFailure();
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
                         "%llu repeats, %llu on the GPU, %llu palettes on the GPU, %llu decoded, %llu from memory, %llu uploads, %.1f MB, "
                         "%llu readbacks, %llu submits, %llu passes, %llu barriers, %llu render passes; %llu waits; per frame %.2f ms present, %.2f ms CPU compose, "
                         "%zu targets\n",
                         (unsigned long long)m_statDraws, (unsigned long long)m_statRtTextures, (unsigned long long)m_statAlphaSplits,
                         (unsigned long long)m_statLoads,
                         (unsigned long long)m_statResolves, (unsigned long long)m_statTransfers,
                         (unsigned long long)m_statCluts, (unsigned long long)m_statRepeats,
                         (unsigned long long)m_statGpuTransfers, (unsigned long long)m_statGpuCluts,
                         (unsigned long long)m_statDecodes, (unsigned long long)m_statVramTextures,
                         (unsigned long long)gpu.uploads, double(gpu.uploadBytes) / 1048576.0,
                         (unsigned long long)m_statReadbacks, (unsigned long long)gpu.submits, (unsigned long long)gpu.passes,
                         (unsigned long long)gpu.barriers, (unsigned long long)gpu.renderPasses, (unsigned long long)gpu.flushes, m_readbackMs / double(s_every),
                         m_composeMs / double(s_every), m_targets.size());
            if (m_checked != 0u)
                std::fprintf(stderr, "[gs:vk:check] %llu targets compared with memory so far\n", (unsigned long long)m_checked);
            m_statRepeats = m_statGpuTransfers = m_statGpuCluts = m_statDecodes = m_statVramTextures = 0;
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
        uint64_t m_statReplDraws = 0; // the GPU has changed memory since the last readback

        std::vector<std::unique_ptr<Target>> m_targets;
        uint64_t m_drawSeq = 0;
        const std::function<uint64_t(const GSDrawState &)> m_contentOf = [this](const GSDrawState &state)
        { return m_vram && state.textureWidth != 0u && state.textureHeight != 0u ? textureContent(state) : 0u; };
        VertexList m_vertices, m_written;
        std::vector<uint16_t, Uninitialised<uint16_t>> m_indices; // empty: the vertices as they come
        GSDrawState m_key, m_keyState;
        uint32_t m_keyClutSlot = 0;
        bool m_keyIndexed = false, m_openedByRun = false;
        bool m_batchRangesKnown = false;
        uint32_t m_batchRanges[3][2] = {}; // colour, depth, texture (bytes)
        bool m_haveKey = false;
        bool m_inFlush = false;

        uint32_t m_currentClutSlot = 0, m_clutNextSlot = 1;
        uint32_t m_clutCbp[2] = {};
        std::vector<ClutSlot> m_cluts;
        std::unordered_map<uint64_t, uint32_t> m_clutByHash;
        std::array<bool, 512> m_clutTrusted{}; // the CPU table's entries that the GPU's palette has too
        uint32_t m_clutUntrusted = 0;
        std::array<uint32_t, 8> m_lastClut{};
        bool m_lastClutValid = false;
        uint64_t m_lastClutSeq = 0;

        // Local memory, by 256-byte block.
        std::array<uint64_t, 256> m_unsent{}, m_cpuStale{};
        std::vector<uint32_t> m_clutBlocks;
        std::array<std::array<uint32_t, 8>, 256> m_gpuWrites{}; // the last ones, for PS2X_VK_STALE
        uint32_t m_gpuWriteNext = 0, m_staleSaid = 0;
        uint64_t m_lastRepair = 0, m_repairGap = 15u, m_repairs = 0; // makeCurrent
        bool m_anyUnsent = false;
        uint64_t m_writeSeq = 1;
        std::array<uint64_t, 16384> m_blockSeq{}, m_blockHash{}, m_blockHashSeq{};
        std::vector<std::pair<uint32_t, uint32_t>> m_runs;
        std::vector<uint32_t> m_blocks;
        std::unordered_map<uint64_t, Place> m_places;
        Place *m_place = nullptr; // of the transfer in progress (m_places keeps its elements in place)

        gsgpu::BuddyAllocator m_texelRoom;
        std::unordered_map<uint64_t, DecodedTexture> m_decoded;
        std::unordered_map<uint64_t, std::vector<uint32_t>> m_textureBlocks;
        std::vector<uint64_t> m_hashes;
        std::vector<uint32_t> m_texels;
        uint64_t m_statRepeats = 0, m_statGpuTransfers = 0, m_statGpuCluts = 0, m_statDecodes = 0,
                 m_statVramTextures = 0;

        static constexpr size_t kPendingLimit = 2u * 1024u * 1024u;
        std::vector<uint8_t> m_pending;
        uint32_t m_pendingFirst = 0, m_pendingPixels = 0, m_pendingBegin = 0, m_pendingEnd = 0;
        GSTransferCommand m_transfer;
        GSTransferSnapshot m_transferState;
        bool m_cpuTransfer = false;

        bool m_failureReported = false;
        const char *m_composeWhy = "ok", *m_composeWhyReported = "";
        uint64_t m_checked = 0;
        uint32_t m_shownFbp = 0;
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
