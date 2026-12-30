#include "runtime/gs/gs_texture_matcher.h"

#include "ThreadNaming.h"
#include "raylib.h" // ExportImage: texture captures
#include "runtime/gs/gs_texture_capture.h"
#include "runtime/gs/ps2_gs_memory.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>

namespace gsrepl
{
    namespace
    {
        constexpr uint32_t PSM_CT32 = 0x00, PSM_CT24 = 0x01, PSM_CT16 = 0x02, PSM_CT16S = 0x0A, PSM_T8 = 0x13,
                           PSM_T4 = 0x14, PSM_T8H = 0x1B, PSM_T4HL = 0x24, PSM_T4HH = 0x2C;

        bool isPalettized(uint32_t psm)
        {
            return psm == PSM_T8 || psm == PSM_T4 || psm == PSM_T8H || psm == PSM_T4HL || psm == PSM_T4HH;
        }

        bool is16Bit(uint32_t psm) { return psm == PSM_CT16 || psm == PSM_CT16S || psm == 0x32u || psm == 0x3Au; }

        // At most this much texture data per frame: entering a new area can
        // finish dozens of replacements at once, and uploading them all in one
        // frame is a visible hitch (the originals show a few frames longer).
        constexpr size_t kUploadBytesPerFrame = 6u * 1024u * 1024u;
    }

    Matcher::Matcher(Upload upload, Release release) : m_upload(std::move(upload)), m_release(std::move(release)) {}

    Matcher::~Matcher() { stopWorker(); }

    void Matcher::setMemory(const uint8_t *vram, ReadVram read, const std::array<uint16_t, 512> *clut)
    {
        m_vram = vram;
        m_read = std::move(read);
        m_clut = clut;
    }

    Matcher::Change Matcher::update()
    {
        const uint64_t version = currentVersion();
        if (version == m_version)
            return Change::None;
        m_version = version;
        const bool wasActive = active();
        m_index = current();
        m_bits.clear();
        if (m_index)
            for (const auto &file : m_index->files)
                m_bits.push_back(file.first.bits);
        std::sort(m_bits.begin(), m_bits.end());
        m_bits.erase(std::unique(m_bits.begin(), m_bits.end()), m_bits.end());
        {
            std::lock_guard lock(m_mutex);
            m_requests.clear();
            m_results.clear();
            m_resultCount.store(0u, std::memory_order_relaxed);
        }
        m_pendingUploads.clear();
        // Keep the uploads whose file is unchanged: rewriting the prompt art
        // must not reload the (possibly huge) texture pack with it.
        for (auto it = m_replacements.begin(); it != m_replacements.end();)
        {
            bool keep = false;
            if (m_index)
            {
                const auto file = m_index->files.find(it->first);
                keep = file != m_index->files.end() && it->second.texture != 0 &&
                       file->second.stamp == it->second.stamp;
            }
            if (keep)
            {
                ++it;
                continue;
            }
            if (it->second.texture != 0)
                m_release(it->second.texture);
            it = m_replacements.erase(it);
        }
        m_hashes.clear();
        m_clutHashKey = ~0ull;
        if (!active())
        {
            stopWorker();
            return wasActive ? Change::Deactivated : Change::None;
        }
        std::cerr << "[gs:vk] texture replacement: " << m_index->files.size() << " textures" << std::endl;
        if (!m_thread.joinable())
        {
            m_stop = false;
            m_thread = std::thread(
                [this]()
                {
                    ThreadNaming::SetCurrentThreadName("TexRepl");
                    worker();
                });
        }
        return wasActive ? Change::Changed : Change::Activated;
    }

    void Matcher::pagesWritten(uint32_t beginByte, uint32_t endByte, bool cpuStale)
    {
        if (!active() || beginByte >= endByte)
            return;
        const uint32_t first = beginByte / kPageBytes, last = std::min((endByte - 1u) / kPageBytes, kPages - 1u);
        for (uint32_t page = first; page <= last; ++page)
        {
            ++m_pageGeneration[page];
            m_pageStale[page] = cpuStale ? 1u : 0u;
        }
    }

    void Matcher::allPagesCurrent()
    {
        for (uint32_t page = 0; page < kPages; ++page)
            if (m_pageStale[page])
            {
                m_pageStale[page] = 0u;
                ++m_pageGeneration[page];
            }
    }

    void Matcher::stopWorker()
    {
        if (!m_thread.joinable())
            return;
        {
            std::lock_guard lock(m_mutex);
            m_stop = true;
        }
        m_cv.notify_all();
        m_thread.join();
    }

    void Matcher::worker()
    {
        for (;;)
        {
            std::pair<Key, std::string> request;
            {
                std::unique_lock lock(m_mutex);
                m_cv.wait(lock, [this]() { return m_stop || !m_requests.empty(); });
                if (m_stop)
                    return;
                request = std::move(m_requests.front());
                m_requests.pop_front();
            }
            auto image = std::make_unique<Image>();
            std::string error;
            if (!loadImage(request.second, *image, error))
            {
                std::cerr << "[gs:vk] replacement " << request.second << ": " << error << std::endl;
                image.reset();
            }
            else
                measureAlpha(*image);
            std::lock_guard lock(m_mutex);
            m_results.emplace_back(request.first, std::move(image));
            m_resultCount.fetch_add(1u, std::memory_order_release);
        }
    }

    void Matcher::uploadLoaded()
    {
        if (m_resultCount.load(std::memory_order_acquire) != 0u)
        {
            std::lock_guard lock(m_mutex);
            for (auto &result : m_results)
                m_pendingUploads.push_back(std::move(result));
            m_results.clear();
            m_resultCount.store(0u, std::memory_order_relaxed);
        }
        while (!m_pendingUploads.empty() && m_uploadedThisFrame < kUploadBytesPerFrame)
        {
            auto result = std::move(m_pendingUploads.front());
            m_pendingUploads.pop_front();
            auto it = m_replacements.find(result.first);
            if (it == m_replacements.end() || !result.second || result.second->levels.empty())
                continue; // index changed meanwhile, or the file failed (stays "requested")
            for (const auto &l : result.second->levels)
                m_uploadedThisFrame += l.data.size();
            it->second.texture = m_upload(*result.second);
            ++m_stats.loaded; // draws still loading never settled their answer: they find it now
        }
    }

    bool Matcher::bufferRange(const GSTex0Reg &tex0, uint32_t &begin, uint32_t &end) const
    {
        // Whole pages from the base page: the GL renderer's bufferRange
        // exactly (no slack row - the page after a texture is often another
        // buffer, and the GL renderer's hits depend on it).
        const uint32_t psm = tex0.psm;
        uint32_t pageW = 64u, pageH = 32u;
        if (is16Bit(psm))
            pageH = 64u;
        else if (psm == PSM_T8)
            pageW = 128u, pageH = 64u;
        else if (psm == PSM_T4)
            pageW = 128u, pageH = 128u;
        const uint32_t height = 1u << std::min<uint32_t>(tex0.th, 10u);
        const uint32_t pagesWide = (std::max<uint32_t>(tex0.tbw, 1u) * 64u + pageW - 1u) / pageW;
        const uint32_t pagesHigh = (height + pageH - 1u) / pageH;
        const uint32_t baseBytes = tex0.tbp0 * 256u;
        begin = baseBytes & ~(kPageBytes - 1u);
        const uint64_t bytes =
            uint64_t(pagesWide) * pagesHigh * kPageBytes + ((baseBytes & (kPageBytes - 1u)) ? kPageBytes : 0u);
        end = static_cast<uint32_t>(std::min<uint64_t>(uint64_t(begin) + bytes, uint64_t(kPages) * kPageBytes));
        return begin < end;
    }

    uint64_t Matcher::hashTextureMemory(const GSDrawState &state)
    {
        // PCSX2 HashTextureLevel(): whole GS blocks of the texture in block
        // order when it covers whole blocks of a format using all 32 bits of
        // its words; otherwise the expanded texels (palette indices / RGBA).
        const GSTex0Reg &tex0 = state.context.tex0;
        const uint32_t psm = tex0.psm, tbp = tex0.tbp0, tbw = tex0.tbw;
        const uint32_t width = 1u << std::min<uint32_t>(tex0.tw, 10u), height = 1u << std::min<uint32_t>(tex0.th, 10u);
        uint32_t bsx = 8, bsy = 8;
        if (is16Bit(psm))
            bsx = 16, bsy = 8;
        else if (psm == PSM_T8)
            bsx = 16, bsy = 16;
        else if (psm == PSM_T4)
            bsx = 32, bsy = 16;
        const bool fullWords = psm == PSM_CT32 || psm == 0x30u || psm == PSM_T8 || psm == PSM_T4;
        ++m_stats.hashed;
        XXH3_state_t st;
        XXH3_64bits_reset(&st);
        if (width >= bsx && height >= bsy && fullWords)
        {
            for (uint32_t y = 0; y < height; y += bsy)
                for (uint32_t x = 0; x < width; x += bsx)
                    XXH3_64bits_update(&st, m_vram + (GSMem::PixelByteAddress(psm, tbp, tbw, x, y) & ~255u), 256u);
            return XXH3_64bits_digest(&st);
        }
        const bool palettized = isPalettized(psm);
        std::vector<uint8_t> row(static_cast<size_t>(width) * (palettized ? 1u : 4u));
        const uint32_t ta0 = state.texa.ta0, ta1 = state.texa.ta1;
        const bool aem = state.texa.aem;
        for (uint32_t y = 0; y < height; ++y)
        {
            for (uint32_t x = 0; x < width; ++x)
            {
                const uint32_t raw = m_read(psm, tbp, tbw, x, y);
                if (palettized)
                {
                    row[x] = static_cast<uint8_t>(raw);
                    continue;
                }
                uint32_t c = raw;
                if (psm == PSM_CT24 || psm == 0x31u)
                    c = (raw & 0x00FFFFFFu) | ((aem && (raw & 0x00FFFFFFu) == 0u) ? 0u : (ta0 << 24));
                else if (is16Bit(psm))
                {
                    const uint32_t a = (raw & 0x8000u) ? ta1 : ((aem && (raw & 0x7FFFu) == 0u) ? 0u : ta0);
                    c = ((raw & 0x1Fu) << 3) | (((raw >> 5) & 0x1Fu) << 11) | (((raw >> 10) & 0x1Fu) << 19) | (a << 24);
                }
                std::memcpy(row.data() + x * 4u, &c, 4u);
            }
            XXH3_64bits_update(&st, row.data(), row.size());
        }
        return XXH3_64bits_digest(&st);
    }

    uint64_t Matcher::hashClut(const GSDrawState &state)
    {
        // PCSX2 GSClut::Read32 buffer: 16 (4-bit) or 256 (8-bit) 32-bit
        // entries in index order; 16-bit palettes expanded with TEXA.
        const GSTex0Reg &tex0 = state.context.tex0;
        const bool fourBit = tex0.psm == PSM_T4 || tex0.psm == PSM_T4HL || tex0.psm == PSM_T4HH;
        const bool sixteen = tex0.cpsm == PSM_CT16 || tex0.cpsm == PSM_CT16S;
        const uint64_t key = (m_clutVersion << 24) ^ (uint64_t(tex0.csa) << 1) ^ (fourBit ? 1u : 0u) ^
                             (uint64_t(tex0.cpsm) << 8) ^
                             (sixteen ? (uint64_t(state.texa.ta0) << 40 ^ uint64_t(state.texa.ta1) << 48 ^
                                         uint64_t(state.texa.aem) << 56)
                                      : 0u);
        if (key == m_clutHashKey)
            return m_clutHash;
        const auto &clut = *m_clut;
        uint32_t entries[256];
        const uint32_t count = fourBit ? 16u : 256u;
        if (!sixteen)
        {
            const uint32_t csa = (tex0.csa & 15u) << 4;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t e = fourBit ? csa + i : std::min((i & ~15u) + csa, 240u) + (i & 15u);
                entries[i] = uint32_t(clut[e & 0xFFu]) | (uint32_t(clut[(e & 0xFFu) + 256u]) << 16);
            }
        }
        else
        {
            const uint32_t base = static_cast<uint32_t>(tex0.csa) << 4;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t raw = clut[(base + i) & 0x1FFu];
                const uint32_t a = (raw & 0x8000u) ? state.texa.ta1
                                                   : ((state.texa.aem && (raw & 0x7FFFu) == 0u) ? 0u : state.texa.ta0);
                entries[i] = ((raw & 0x1Fu) << 3) | (((raw >> 5) & 0x1Fu) << 11) | (((raw >> 10) & 0x1Fu) << 19) | (a << 24);
            }
        }
        m_clutHashKey = key;
        m_clutHash = XXH3_64bits(entries, count * 4u);
        return m_clutHash;
    }

    bool Matcher::decode(const GSDrawState &state, std::vector<uint8_t> &out, int &outWidth, int &outHeight)
    {
        const GSTex0Reg &tex0 = state.context.tex0;
        const uint32_t psm = tex0.psm & 0x3Fu;
        const bool palettized = isPalettized(psm);
        if (!palettized && psm != PSM_CT32 && psm != PSM_CT24 && psm != PSM_CT16 && psm != PSM_CT16S)
            return false;
        const uint32_t width = 1u << std::min<uint32_t>(tex0.tw, 10u);
        const uint32_t height = 1u << std::min<uint32_t>(tex0.th, 10u);
        uint32_t palette[256] = {};
        if (palettized)
        {
            const bool fourBit = tex0.psm == PSM_T4 || tex0.psm == PSM_T4HL || tex0.psm == PSM_T4HH;
            const bool sixteen = tex0.cpsm == PSM_CT16 || tex0.cpsm == PSM_CT16S;
            const auto &clut = *m_clut;
            const uint32_t count = fourBit ? 16u : 256u;
            if (!sixteen)
            {
                const uint32_t csa = (tex0.csa & 15u) << 4;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint32_t e = fourBit ? csa + i : std::min((i & ~15u) + csa, 240u) + (i & 15u);
                    const uint32_t lo = clut[e & 0xFFu], hi = clut[(e & 0xFFu) + 256u];
                    palette[i] = (lo & 0xFFu) | ((lo >> 8) << 8) | ((hi & 0xFFu) << 16) | ((hi >> 8) << 24);
                }
            }
            else
            {
                const uint32_t base = static_cast<uint32_t>(tex0.csa) << 4;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint32_t raw = clut[(base + i) & 0x1FFu];
                    const uint32_t a = (raw & 0x8000u)
                                           ? state.texa.ta1
                                           : ((state.texa.aem && (raw & 0x7FFFu) == 0u) ? 0u : state.texa.ta0);
                    palette[i] = ((raw & 0x1Fu) << 3) | (((raw >> 5) & 0x1Fu) << 11) | (((raw >> 10) & 0x1Fu) << 19) |
                                 (a << 24);
                }
            }
        }
        std::vector<uint8_t> rgba(size_t(width) * height * 4u);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                const uint32_t raw = m_read(psm, tex0.tbp0, tex0.tbw, x, y);
                uint32_t c = raw;
                if (palettized)
                    c = palette[raw & 0xFFu];
                else if (psm == PSM_CT24)
                    c = (raw & 0x00FFFFFFu) |
                        ((state.texa.aem && (raw & 0x00FFFFFFu) == 0u) ? 0u : (uint32_t(state.texa.ta0) << 24));
                else if (is16Bit(psm))
                {
                    const uint32_t a = (raw & 0x8000u)
                                           ? state.texa.ta1
                                           : ((state.texa.aem && (raw & 0x7FFFu) == 0u) ? 0u : state.texa.ta0);
                    c = ((raw & 0x1Fu) << 3) | (((raw >> 5) & 0x1Fu) << 11) | (((raw >> 10) & 0x1Fu) << 19) | (a << 24);
                }
                std::memcpy(rgba.data() + (size_t(y) * width + x) * 4u, &c, 4u);
            }
        out = std::move(rgba);
        outWidth = static_cast<int>(width);
        outHeight = static_cast<int>(height);
        return true;
    }

    bool Matcher::captureKeyRequested(const Key &key)
    {
        // A request that never matches stays pending for good: comparing
        // parsed keys keeps that free per draw.
        const uint64_t generation = gsTextureCaptureGeneration();
        if (generation != m_captureGeneration)
        {
            m_captureGeneration = generation;
            m_captureKeys.clear();
            gsTextureCaptureNames(m_captureNames);
            for (const std::string &name : m_captureNames)
            {
                unsigned long long tex0 = 0, clut = 0;
                unsigned bits = 0;
                if (std::sscanf(name.c_str(), "%16llx-%16llx-%8x", &tex0, &clut, &bits) == 3)
                {
                    Key parsed;
                    parsed.tex0Hash = tex0;
                    parsed.clutHash = clut;
                    parsed.bits = bits;
                    m_captureKeys.push_back(parsed);
                }
            }
        }
        for (const Key &wanted : m_captureKeys)
            if (wanted == key)
                return true;
        return false;
    }

    void Matcher::serveCapture(const GSDrawState &state, const Key &key)
    {
        if (!gsTextureCaptureWanted() || !captureKeyRequested(key))
            return;
        char name[64];
        std::snprintf(name, sizeof(name), "%016llx-%016llx-%08x.png", static_cast<unsigned long long>(key.tex0Hash),
                      static_cast<unsigned long long>(key.clutHash), key.bits);
        const std::string path = gsTextureCaptureTake(name);
        std::vector<uint8_t> rgba;
        int width = 0, height = 0;
        if (path.empty() || !decode(state, rgba, width, height))
            return;
        // Once per texture and small (a font sheet): written right here.
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        ::Image image{rgba.data(), width, height, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
        ExportImage(image, path.c_str());
    }

    uint32_t Matcher::lookup(const GSDrawState &state, const std::function<uint64_t(const GSDrawState &)> &content)
    {
        if (!active() || m_vram == nullptr || m_clut == nullptr)
            return 0u;
        const GSContext &ctx = state.context;
        const GSTex0Reg &tex0 = ctx.tex0;
        const uint32_t psm = tex0.psm;
        const bool palettized = isPalettized(psm);
        if (!palettized && psm != PSM_CT32 && psm != PSM_CT24 && psm != PSM_CT16 && psm != PSM_CT16S)
            return 0u;
        if ((ctx.clamp & 3u) >= 2u || ((ctx.clamp >> 2) & 3u) >= 2u)
            return 0u; // region clamp / repeat: not supported by replacements
        ++m_stats.draws;
        const bool texa = !palettized && psm != PSM_CT32;
        const uint32_t bits = makeBits(psm, tex0.tw, tex0.th, texa ? state.texa.ta0 : 0u, texa ? state.texa.aem : 0u,
                                       texa ? state.texa.ta1 : 0u);
        // No file for a texture of this format and size: nothing to hash.
        static const bool s_every = std::getenv("PS2X_TEXREPL_LOG_MISSES") != nullptr;
        if (!s_every && !std::binary_search(m_bits.begin(), m_bits.end(), bits) && !gsTextureCaptureWanted())
        {
            ++m_stats.misses;
            return 0u;
        }
        uint32_t begin = 0, end = 0;
        if (!bufferRange(tex0, begin, end))
            return 0u;
        uint64_t generation = 1;
        for (uint32_t page = begin / kPageBytes; page <= std::min((end - 1u) / kPageBytes, kPages - 1u); ++page)
        {
            if (m_pageStale[page])
                return 0u; // drawn by the GPU (render-to-texture): never a replacement
            generation += m_pageGeneration[page];
        }
        const uint64_t texKey = uint64_t(tex0.tbp0) | uint64_t(tex0.tbw) << 14 | uint64_t(psm) << 20 |
                                uint64_t(tex0.tw) << 26 | uint64_t(tex0.th) << 30 |
                                (texa ? (uint64_t(state.texa.ta0) << 34 | uint64_t(state.texa.aem) << 42 |
                                         uint64_t(state.texa.ta1) << 43)
                                      : 0u);
        Hashed &hashed = m_hashes[texKey];
        if (hashed.generation != generation)
        {
            // The games upload the same textures into the same few places over
            // and over: a thousand hashes a picture otherwise.
            const uint64_t bytes = content ? content(state) : 0u;
            if (bytes == 0u)
                hashed.hash = hashTextureMemory(state);
            else
            {
                const uint64_t about[2] = {bytes, texKey & ~uint64_t{0x3FFF}}; // wherever it is
                if (m_contentHashes.size() >= 65536u)
                    m_contentHashes.clear();
                const auto [it, isNew] = m_contentHashes.try_emplace(XXH3_64bits(about, sizeof(about)));
                if (isNew)
                    it->second = hashTextureMemory(state);
                hashed.hash = it->second;
            }
            hashed.generation = generation;
            hashed.resolved = false; // the bytes changed: resolve again
            hashed.replacement = 0;
        }
        Key key;
        key.tex0Hash = hashed.hash;
        key.clutHash = palettized ? hashClut(state) : 0u;
        key.bits = bits;
        serveCapture(state, key);
        // A palettized texture's answer also depends on its palette: settled
        // only for direct colour. (The GL renderer settles both, so a texture
        // drawn with a second palette keeps the first palette's answer.)
        if (hashed.resolved && !palettized)
        {
            if (hashed.replacement != 0u)
                ++m_stats.hits;
            else
                ++m_stats.misses;
            return hashed.replacement;
        }
        const auto file = m_index->files.find(key);
        if (file == m_index->files.end())
        {
            ++m_stats.misses;
            hashed.resolved = true; // no replacement for this texture at all
            static const bool s_logMisses = std::getenv("PS2X_TEXREPL_LOG_MISSES") != nullptr;
            if (s_logMisses)
                std::fprintf(stderr, "[texrepl] miss %016llx-%016llx-%08x tbp=%u tbw=%u\n",
                             (unsigned long long)key.tex0Hash, (unsigned long long)key.clutHash, key.bits, tex0.tbp0,
                             tex0.tbw);
            return 0u;
        }
        ++m_stats.hits;
        Replacement &replacement = m_replacements[key];
        if (replacement.texture != 0u)
        {
            hashed.resolved = true;
            hashed.replacement = replacement.texture;
            return replacement.texture;
        }
        if (!replacement.requested)
        {
            replacement.requested = true;
            replacement.stamp = file->second.stamp;
            // The prompt art loads inline, so a pad context change swaps the
            // prompts within the same frame. Pack textures always load on the
            // worker: loading them here would stall the render thread.
            if (file->second.inlineLoad)
            {
                Image image;
                std::string error;
                if (loadImage(file->second.path, image, error) && !image.levels.empty())
                {
                    measureAlpha(image);
                    replacement.texture = m_upload(image);
                    ++m_stats.loaded;
                    hashed.resolved = replacement.texture != 0u;
                    hashed.replacement = replacement.texture;
                    return replacement.texture;
                }
                std::cerr << "[gs:vk] replacement " << file->second.path << ": " << error << std::endl;
                return 0u; // stays "requested": the game's own art shows
            }
            {
                std::lock_guard lock(m_mutex);
                m_requests.emplace_back(key, file->second.path);
            }
            m_cv.notify_one();
        }
        return 0u; // loading: the original texture this time
    }
}
