#include "runtime/gs/gs_texture_replacements.h"

#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#include "bcdec.h"

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace gsrepl
{
    namespace
    {
        std::mutex g_mutex;
        std::shared_ptr<const Index> g_index;
        std::atomic<uint64_t> g_version{0};

        // GL internal formats (glext.h names).
        constexpr uint32_t kGlRgba8 = 0x8058;
        constexpr uint32_t kGlBc1 = 0x83F1; // GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
        constexpr uint32_t kGlBc2 = 0x83F2; // GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
        constexpr uint32_t kGlBc3 = 0x83F3; // GL_COMPRESSED_RGBA_S3TC_DXT5_EXT
        constexpr uint32_t kGlBc7 = 0x8E8C; // GL_COMPRESSED_RGBA_BPTC_UNORM

        uint32_t readU32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

        bool hasSuffix(const std::string &s, const char *suffix)
        {
            const size_t n = std::strlen(suffix);
            if (s.size() < n)
                return false;
            for (size_t i = 0; i < n; ++i)
                if (std::tolower(static_cast<unsigned char>(s[s.size() - n + i])) != suffix[i])
                    return false;
            return true;
        }

        bool loadDds(const std::string &path, Image &out, std::string &error)
        {
            std::ifstream in(path, std::ios::binary);
            in.seekg(0, std::ios::end);
            std::vector<uint8_t> file(in ? static_cast<size_t>(in.tellg()) : 0u);
            in.seekg(0);
            in.read(reinterpret_cast<char *>(file.data()), static_cast<std::streamsize>(file.size()));
            file.resize(static_cast<size_t>(std::max<std::streamsize>(0, in.gcount())));
            if (file.size() < 128 || std::memcmp(file.data(), "DDS ", 4) != 0)
            {
                error = "not a DDS file";
                return false;
            }
            const uint8_t *h = file.data();
            const uint32_t height = readU32(h + 12), width = readU32(h + 16);
            const uint32_t mipCount = std::max<uint32_t>(1u, readU32(h + 28));
            const uint32_t pfFlags = readU32(h + 80), fourCC = readU32(h + 84), rgbBits = readU32(h + 88);
            const uint32_t rMask = readU32(h + 92);
            size_t offset = 128;
            uint32_t blockBytes = 0;
            if (pfFlags & 0x4u) // DDPF_FOURCC
            {
                auto cc = [](const char *s) { return uint32_t(s[0]) | uint32_t(s[1]) << 8 | uint32_t(s[2]) << 16 | uint32_t(s[3]) << 24; };
                if (fourCC == cc("DXT1"))
                    out.glFormat = kGlBc1, blockBytes = 8;
                else if (fourCC == cc("DXT2") || fourCC == cc("DXT3"))
                    out.glFormat = kGlBc2, blockBytes = 16;
                else if (fourCC == cc("DXT4") || fourCC == cc("DXT5"))
                    out.glFormat = kGlBc3, blockBytes = 16;
                else if (fourCC == cc("DX10"))
                {
                    if (file.size() < 148)
                    {
                        error = "truncated DX10 header";
                        return false;
                    }
                    const uint32_t dxgi = readU32(h + 128);
                    offset = 148;
                    if (dxgi == 70 || dxgi == 71 || dxgi == 72)
                        out.glFormat = kGlBc1, blockBytes = 8;
                    else if (dxgi == 73 || dxgi == 74 || dxgi == 75)
                        out.glFormat = kGlBc2, blockBytes = 16;
                    else if (dxgi == 76 || dxgi == 77 || dxgi == 78)
                        out.glFormat = kGlBc3, blockBytes = 16;
                    else if (dxgi == 97 || dxgi == 98 || dxgi == 99)
                        out.glFormat = kGlBc7, blockBytes = 16;
                    else if (dxgi == 28 || dxgi == 29 || dxgi == 87 || dxgi == 88 || dxgi == 91)
                        out.glFormat = kGlRgba8; // R8G8B8A8 / B8G8R8A8
                    else
                    {
                        error = "unsupported DXGI format " + std::to_string(dxgi);
                        return false;
                    }
                    if (out.glFormat == kGlRgba8)
                    {
                        const bool bgra = dxgi == 87 || dxgi == 88 || dxgi == 91;
                        out.compressed = false;
                        uint32_t w = width, ht = height;
                        for (uint32_t level = 0; level < mipCount && w && ht; ++level)
                        {
                            const size_t bytes = size_t(w) * ht * 4u;
                            if (offset + bytes > file.size())
                                break;
                            Image::Level l{w, ht, std::vector<uint8_t>(file.begin() + offset, file.begin() + offset + bytes)};
                            if (bgra)
                                for (size_t i = 0; i < bytes; i += 4)
                                    std::swap(l.data[i], l.data[i + 2]);
                            out.levels.push_back(std::move(l));
                            offset += bytes;
                            w = std::max(1u, w / 2u);
                            ht = std::max(1u, ht / 2u);
                        }
                        return !out.levels.empty();
                    }
                }
                else
                {
                    error = "unsupported FourCC";
                    return false;
                }
                out.compressed = true;
                uint32_t w = width, ht = height;
                for (uint32_t level = 0; level < mipCount; ++level)
                {
                    const size_t bytes = size_t(std::max(1u, (w + 3u) / 4u)) * std::max(1u, (ht + 3u) / 4u) * blockBytes;
                    if (offset + bytes > file.size())
                        break;
                    out.levels.push_back({w, ht, std::vector<uint8_t>(file.begin() + offset, file.begin() + offset + bytes)});
                    offset += bytes;
                    if (w == 1u && ht == 1u)
                        break;
                    w = std::max(1u, w / 2u);
                    ht = std::max(1u, ht / 2u);
                }
                return !out.levels.empty();
            }
            if ((pfFlags & 0x40u) && (rgbBits == 32u || rgbBits == 24u)) // DDPF_RGB
            {
                // Uncompressed: converted to RGBA8 (alpha 0x80 = opaque on the GS scale).
                out.glFormat = kGlRgba8;
                out.compressed = false;
                const bool bgr = rMask == 0x00FF0000u;
                const bool alpha = (pfFlags & 0x1u) != 0u && rgbBits == 32u;
                const uint32_t bpp = rgbBits / 8u;
                uint32_t w = width, ht = height;
                for (uint32_t level = 0; level < mipCount && w && ht; ++level)
                {
                    const size_t bytes = size_t(w) * ht * bpp;
                    if (offset + bytes > file.size())
                        break;
                    Image::Level l{w, ht, std::vector<uint8_t>(size_t(w) * ht * 4u)};
                    for (size_t i = 0, o = 0; i < bytes; i += bpp, o += 4)
                    {
                        const uint8_t *p = file.data() + offset + i;
                        l.data[o] = bgr ? p[2] : p[0];
                        l.data[o + 1] = p[1];
                        l.data[o + 2] = bgr ? p[0] : p[2];
                        l.data[o + 3] = alpha ? p[3] : 0x80u;
                    }
                    out.levels.push_back(std::move(l));
                    offset += bytes;
                    w = std::max(1u, w / 2u);
                    ht = std::max(1u, ht / 2u);
                }
                return !out.levels.empty();
            }
            error = "unsupported DDS pixel format";
            return false;
        }

        bool loadPng(const std::string &path, Image &out, std::string &error)
        {
            ::Image image = LoadImage(path.c_str());
            if (!image.data)
            {
                error = "cannot decode PNG";
                return false;
            }
            ImageFormat(&image, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
            out.glFormat = kGlRgba8;
            out.compressed = false;
            Image::Level level{static_cast<uint32_t>(image.width), static_cast<uint32_t>(image.height), {}};
            level.data.assign(static_cast<uint8_t *>(image.data),
                              static_cast<uint8_t *>(image.data) + size_t(image.width) * image.height * 4u);
            UnloadImage(image);
            out.levels.push_back(std::move(level));
            return true;
        }
    }

    std::optional<Key> parseFileNameRaw(const std::string &fileName);

    std::optional<Key> parseFileName(const std::string &fileName)
    {
        auto parsed = parseFileNameRaw(fileName);
        if (parsed)
            parsed->bits &= ~(1u << 14); // bit 14 was TCC in older PCSX2 dumps; unused (PCSX2 RemoveUnusedBits)
        return parsed;
    }

    std::optional<Key> parseFileNameRaw(const std::string &fileName)
    {
        if (!hasSuffix(fileName, ".dds") && !hasSuffix(fileName, ".png"))
            return std::nullopt;
        Key key{};
        char extensionDot = 0;
        // Formats from PCSX2 GSTextureReplacements (palettized first).
        if (std::sscanf(fileName.c_str(), "%" SCNx64 "-%" SCNx64 "-%08x%c", &key.tex0Hash, &key.clutHash, &key.bits,
                        &extensionDot) == 4 &&
            extensionDot == '.')
            return key;
        key = {};
        extensionDot = 0;
        if (std::sscanf(fileName.c_str(), "%" SCNx64 "-%08x%c", &key.tex0Hash, &key.bits, &extensionDot) == 3 &&
            extensionDot == '.')
        {
            key.clutHash = 0;
            return key;
        }
        return std::nullopt;
    }

    std::shared_ptr<const Index> current()
    {
        std::lock_guard lock(g_mutex);
        return g_index;
    }

    uint64_t stampForFile(const std::string &path)
    {
        std::error_code ec;
        const auto size = std::filesystem::file_size(path, ec);
        if (ec)
            return 0u;
        const auto time = std::filesystem::last_write_time(path, ec);
        const uint64_t t = ec ? 0u : static_cast<uint64_t>(time.time_since_epoch().count());
        return (t * 1000003ull) ^ static_cast<uint64_t>(size);
    }

    void setCurrent(std::shared_ptr<const Index> index)
    {
        {
            std::lock_guard lock(g_mutex);
            g_index = std::move(index);
        }
        g_version.fetch_add(1u, std::memory_order_release);
    }

    uint64_t currentVersion()
    {
        return g_version.load(std::memory_order_acquire);
    }

    bool loadImage(const std::string &path, Image &out, std::string &error)
    {
        out = {};
        if (hasSuffix(path, ".dds"))
            return loadDds(path, out, error);
        return loadPng(path, out, error);
    }

    namespace
    {
        // Two values the alpha of all 16 texels of a BC7 block lies between:
        // that of the end points. False: not looked at (reserved mode).
        bool bc7AlphaBounds(const uint8_t *block, uint32_t &low, uint32_t &high)
        {
            uint64_t half[2];
            std::memcpy(half, block, 16);
            const auto bits = [&](uint32_t at, uint32_t count)
            {
                const uint64_t v = at >= 64u ? half[1] >> (at - 64u) : at == 0u ? half[0] : (half[0] >> at) | (half[1] << (64u - at));
                return static_cast<uint32_t>(v & ((1ull << count) - 1u));
            };
            uint32_t mode = 0;
            while (mode < 8u && ((block[0] >> mode) & 1u) == 0u)
                ++mode;
            low = 255u;
            high = 0u;
            const auto add = [&](uint32_t alpha)
            {
                low = std::min(low, alpha);
                high = std::max(high, alpha);
            };
            if (mode <= 3u) // no alpha
                add(255u);
            else if (mode <= 5u)
            {
                // A colour channel may be stored in place of alpha.
                const uint32_t rotation = bits(mode + 1u, 2u);
                for (uint32_t i = 0; i < 2u; ++i)
                    if (mode == 4u)
                    {
                        const uint32_t v = rotation == 0u ? bits(38u + 6u * i, 6u) : bits(8u + 10u * (rotation - 1u) + 5u * i, 5u);
                        add(rotation == 0u ? (v << 2) | (v >> 4) : (v << 3) | (v >> 2));
                    }
                    else
                    {
                        const uint32_t v = rotation == 0u ? bits(50u + 8u * i, 8u) : bits(8u + 14u * (rotation - 1u) + 7u * i, 7u);
                        add(rotation == 0u ? v : (v << 1) | (v >> 6));
                    }
            }
            else if (mode == 6u)
                for (uint32_t i = 0; i < 2u; ++i)
                    add((bits(49u + 7u * i, 7u) << 1) | bits(63u + i, 1u));
            else if (mode == 7u)
                for (uint32_t i = 0; i < 4u; ++i)
                {
                    const uint32_t v = (bits(74u + 5u * i, 5u) << 1) | bits(94u + i, 1u);
                    add((v << 2) | (v >> 4));
                }
            else
                return false;
            return true;
        }
    }

    void measureAlpha(Image &image)
    {
        uint32_t low = 255u, high = 0u;
        size_t blockBytes = 16u;
        void (*decode)(const void *, void *, int) = nullptr;
        switch (image.compressed ? image.glFormat : 0u)
        {
        case 0u: break;
        case kGlBc1: decode = bcdec_bc1, blockBytes = 8u; break;
        case kGlBc2: decode = bcdec_bc2; break;
        case kGlBc3: decode = bcdec_bc3; break;
        case kGlBc7: decode = bcdec_bc7; break;
        default: low = 0u, high = 255u; break;
        }
        for (const Image::Level &level : image.levels)
        {
            if (!image.compressed)
            {
                for (size_t i = 3; i < level.data.size(); i += 4)
                {
                    low = std::min<uint32_t>(low, level.data[i]);
                    high = std::max<uint32_t>(high, level.data[i]);
                }
                continue;
            }
            if (decode == nullptr)
                break;
            const uint32_t bw = (level.width + 3u) / 4u, bh = (level.height + 3u) / 4u;
            for (uint32_t block = 0; block < bw * bh && (block + 1u) * blockBytes <= level.data.size(); ++block)
            {
                const uint8_t *data = level.data.data() + block * blockBytes;
                const uint32_t x = block % bw * 4u, y = block / bw * 4u;
                const uint32_t columns = std::min(level.width - x, 4u), rows = std::min(level.height - y, 4u);
                // Nearly every block changes nothing, which its end points say
                // without decoding it.
                uint32_t from = 0, to = 0;
                if (image.glFormat == kGlBc7 && bc7AlphaBounds(data, from, to) && from >= low && to <= high)
                    continue;
                uint8_t texels[64];
                decode(data, texels, 16);
                for (uint32_t row = 0; row < rows; ++row)
                    for (uint32_t column = 0; column < columns; ++column)
                    {
                        const uint32_t alpha = texels[(row * 4u + column) * 4u + 3u];
                        low = std::min(low, alpha);
                        high = std::max(high, alpha);
                    }
            }
        }
        image.alphaLow = static_cast<uint8_t>(std::min(low, high));
        image.alphaHigh = static_cast<uint8_t>(high);
    }

    bool decodeRgba(const Image &image, std::vector<uint8_t> &rgba, uint32_t &width, uint32_t &height)
    {
        if (image.levels.empty())
            return false;
        const Image::Level &level = image.levels[0];
        width = level.width;
        height = level.height;
        if (width == 0u || height == 0u)
            return false;
        const size_t pixels = size_t(width) * height;
        if (!image.compressed)
        {
            if (level.data.size() < pixels * 4u)
                return false;
            rgba.assign(level.data.begin(), level.data.begin() + static_cast<std::ptrdiff_t>(pixels * 4u));
            return true;
        }
        size_t blockBytes = 16u;
        void (*decode)(const void *, void *, int) = nullptr;
        switch (image.glFormat)
        {
        case kGlBc1: decode = bcdec_bc1, blockBytes = 8u; break;
        case kGlBc2: decode = bcdec_bc2; break;
        case kGlBc3: decode = bcdec_bc3; break;
        case kGlBc7: decode = bcdec_bc7; break;
        default: return false;
        }
        const uint32_t bw = (width + 3u) / 4u, bh = (height + 3u) / 4u;
        if (level.data.size() < size_t(bw) * bh * blockBytes)
            return false; // never read past the file's data
        // Whole blocks into a padded buffer, then cropped to the image.
        const uint32_t pw = bw * 4u;
        std::vector<uint8_t> padded(size_t(pw) * bh * 4u * 4u);
        for (uint32_t by = 0; by < bh; ++by)
            for (uint32_t bx = 0; bx < bw; ++bx)
                decode(level.data.data() + (size_t(by) * bw + bx) * blockBytes,
                       padded.data() + (size_t(by) * 4u * pw + bx * 4u) * 4u, static_cast<int>(pw * 4u));
        rgba.resize(pixels * 4u);
        for (uint32_t y = 0; y < height; ++y)
            std::memcpy(rgba.data() + size_t(y) * width * 4u, padded.data() + size_t(y) * pw * 4u, size_t(width) * 4u);
        return true;
    }
}
