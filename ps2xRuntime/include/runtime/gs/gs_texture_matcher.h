#pragma once

// Texture replacement matching for a GPU renderer that is not the GL one (the
// Vulkan renderer): the GL renderer's replacementTexture and its helpers
// (gs_gpu_renderer.cpp), minus the GL calls. The GL renderer keeps its own
// copy for now; keep the two in step (hash format, what is never replaced).
//
// The renderer owns the GPU textures (the Upload / Release callbacks) and a
// CPU copy of local memory that it keeps current where it can: hashing reads
// that copy, and pages the GPU wrote since (render-to-texture) are never
// replaced. See pagesWritten.

#include "runtime/gs/gs_texture_replacements.h"
#include "runtime/gs/gs_types.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace gsrepl
{
    class Matcher
    {
    public:
        // A GPU texture made from a decoded image (0 on failure), and freed.
        using Upload = std::function<uint32_t(const Image &)>;
        using Release = std::function<void(uint32_t)>;
        // The CPU copy's reader: the value at a GS pixel (the GS swizzle).
        using ReadVram = std::function<uint32_t(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)>;

        Matcher(Upload upload, Release release);
        ~Matcher();

        // vram: the CPU copy (4 MB); clut: the CPU CLUT table it loads.
        void setMemory(const uint8_t *vram, ReadVram read, const std::array<uint16_t, 512> *clut);

        // Between frames. Activated: the CPU copy must be made current and
        // allPagesCurrent() called; the renderer mirrors uploads and palette
        // loads into it from now on. Released textures are freed through
        // Release before this returns.
        enum class Change
        {
            None,
            Activated,
            Changed,
            Deactivated
        };
        Change update();
        bool active() const { return m_index && !m_index->files.empty(); }

        // Local memory [begin, end) changed: in the CPU copy too (cpuStale
        // false: an upload it mirrored), or only on the GPU (a resolve, a
        // local->local copy): those pages are not hashed until current again.
        void pagesWritten(uint32_t beginByte, uint32_t endByte, bool cpuStale);
        // The whole CPU copy was refreshed from the GPU.
        void allPagesCurrent();
        // The CPU CLUT table was loaded.
        void clutLoaded() { ++m_clutVersion; }

        // Once per presented frame: the upload budget starts again.
        void beginFrame() { m_uploadedThisFrame = 0; }
        // Images the worker finished -> Upload, within the frame's budget.
        void uploadLoaded();
        // The replacement texture for this draw's texture (0: draw the
        // original, also while the replacement is still loading). Serves
        // texture capture requests (gs_texture_capture.h) on the way.
        // `content`: names the bytes of a state's texture (the same bytes, the
        // same number; 0: not known), so that bytes seen before need no hashing.
        uint32_t lookup(const GSDrawState &state, const std::function<uint64_t(const GSDrawState &)> &content = {});

        struct Stats
        {
            uint64_t draws = 0, hits = 0, misses = 0, loaded = 0, hashed = 0;
        };
        Stats takeStats()
        {
            Stats s = m_stats;
            m_stats = {};
            return s;
        }

    private:
        static constexpr uint32_t kPageBytes = 8192u;
        static constexpr uint32_t kPages = 512u;

        uint64_t hashTextureMemory(const GSDrawState &state);
        uint64_t hashClut(const GSDrawState &state);
        bool decode(const GSDrawState &state, std::vector<uint8_t> &out, int &width, int &height);
        bool captureKeyRequested(const Key &key);
        void serveCapture(const GSDrawState &state, const Key &key);
        void worker();
        void stopWorker();
        bool bufferRange(const GSTex0Reg &tex0, uint32_t &begin, uint32_t &end) const;

        Upload m_upload;
        Release m_release;
        const uint8_t *m_vram = nullptr;
        ReadVram m_read;
        const std::array<uint16_t, 512> *m_clut = nullptr;

        std::shared_ptr<const Index> m_index;
        uint64_t m_version = ~0ull;
        std::vector<uint32_t> m_bits; // the Key::bits there are files for, sorted

        struct Replacement
        {
            uint32_t texture = 0;
            bool requested = false;
            uint64_t stamp = 0;
        };
        std::unordered_map<Key, Replacement, KeyHash> m_replacements;

        // Per texture (address, format, size, TEXA): its hash while the pages
        // under it keep their generation, and the settled answer.
        struct Hashed
        {
            uint64_t generation = 0, hash = 0;
            bool resolved = false;
            uint32_t replacement = 0;
        };
        std::unordered_map<uint64_t, Hashed> m_hashes;
        std::unordered_map<uint64_t, uint64_t> m_contentHashes; // content and format -> Key::tex0Hash
        std::array<uint32_t, kPages> m_pageGeneration{};
        std::array<uint8_t, kPages> m_pageStale{};

        uint64_t m_clutVersion = 0, m_clutHashKey = ~0ull, m_clutHash = 0;

        uint64_t m_captureGeneration = ~0ull;
        std::vector<Key> m_captureKeys;
        std::vector<std::string> m_captureNames;

        // The worker: decodes pack files off the render thread.
        std::thread m_thread;
        std::mutex m_mutex;
        std::condition_variable m_cv;
        bool m_stop = false;
        std::deque<std::pair<Key, std::string>> m_requests;
        std::vector<std::pair<Key, std::unique_ptr<Image>>> m_results;
        std::atomic<uint32_t> m_resultCount{0};
        std::deque<std::pair<Key, std::unique_ptr<Image>>> m_pendingUploads;
        size_t m_uploadedThisFrame = 0;

        Stats m_stats;
    };
}
