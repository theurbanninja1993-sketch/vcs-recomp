#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <utility>
#include <cstdlib>
#include <tuple>
#include <set>
#include <mutex>
#include <vector>
#include <unordered_map>
#include <iostream>
// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include "ps2_vif1_parallel.h"
#include <algorithm>
#include <map>

extern std::atomic<uint64_t> g_ps2PresentedFrameCounter; // ps2_runtime.h
#include <cstring>

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    // UNPACK without masking and with CL == WL, so vector i lands at vuAddr + i:
    // what the general per-vector loop in processVIF1Data computes for that case,
    // specialised by format and STMOD mode (0 none, 1 offset, 2 difference; 3
    // behaves as 0). Fields a format does not unpack keep their value, and the
    // offset modes add ROW to all four, as there.
    template <uint32_t VN, uint32_t VL, uint32_t Mode>
    void unpackLinear(uint8_t *vu, uint32_t vuAddr, const uint8_t *src, uint32_t count, bool zeroExtend, uint32_t *row)
    {
        constexpr uint32_t components = VN + 1u;
        constexpr bool rgba5551 = VL == 3u && VN == 3u;
        constexpr uint32_t bytesPerVector = rgba5551 ? 2u : components * (VL == 0u ? 4u : VL == 1u ? 2u : 1u);
        for (uint32_t i = 0; i < count; ++i, src += bytesPerVector)
        {
            uint8_t *dest = vu + ((vuAddr + i) & 0x3FFu) * 16u;
            uint32_t lanes[4];
            if constexpr (components > 1u && components < 4u)
                std::memcpy(lanes, dest, sizeof(lanes));
            if constexpr (rgba5551)
            {
                uint16_t packed;
                std::memcpy(&packed, src, sizeof(packed));
                lanes[0] = (packed & 0x1Fu) << 3;
                lanes[1] = ((packed >> 5) & 0x1Fu) << 3;
                lanes[2] = ((packed >> 10) & 0x1Fu) << 3;
                lanes[3] = ((packed >> 15) & 0x01u) << 7;
            }
            else
            {
                for (uint32_t c = 0; c < components; ++c)
                {
                    uint32_t value;
                    if constexpr (VL == 0u)
                        std::memcpy(&value, src + c * 4u, 4);
                    else if constexpr (VL == 1u)
                    {
                        uint16_t raw;
                        std::memcpy(&raw, src + c * 2u, 2);
                        value = zeroExtend ? raw : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    }
                    else
                    {
                        const uint8_t raw = src[c];
                        value = zeroExtend ? raw : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    }
                    lanes[c] = value;
                }
                if constexpr (components == 1u)
                    lanes[1] = lanes[2] = lanes[3] = lanes[0];
            }
            if constexpr ((Mode == 1u || Mode == 2u) && !rgba5551)
            {
                for (uint32_t field = 0; field < 4u; ++field)
                {
                    lanes[field] += row[field];
                    if constexpr (Mode == 2u)
                        row[field] = lanes[field];
                }
            }
            std::memcpy(dest, lanes, sizeof(lanes));
        }
    }

    using UnpackLinearFn = void (*)(uint8_t *, uint32_t, const uint8_t *, uint32_t, bool, uint32_t *);
    template <uint32_t Index>
    constexpr UnpackLinearFn unpackLinearAt()
    {
        constexpr uint32_t vn = Index & 3u, vl = (Index >> 2) & 3u, mode = Index >> 4;
        if constexpr (vl == 3u && vn != 3u)
            return nullptr; // not a format; the general path keeps its raw copy
        else
            return &unpackLinear<vn, vl, mode == 3u ? 0u : mode>;
    }
    template <uint32_t... I>
    constexpr std::array<UnpackLinearFn, sizeof...(I)> unpackLinearTable(std::integer_sequence<uint32_t, I...>)
    {
        return {unpackLinearAt<I>()...};
    }
    // Indexed by vn | vl << 2 | mode << 4.
    constexpr auto kUnpackLinear = unpackLinearTable(std::make_integer_sequence<uint32_t, 64>{});

    // Masked UNPACK with CL == WL, so again vector i lands at vuAddr + i, and
    // STMOD none or offset: the general loop's result for that case. Each field
    // takes the data (plus ROW in offset mode), ROW, COL[row] or its old value
    // by the 2-bit STMASK selector of its write-cycle row (rows past the fourth
    // use the fourth), here as a lane mask per source instead of a branch per
    // field. LCS sends most of its vertex data this way (masked V2-8 and V3-16,
    // CL = WL = 1).
    // The first N (1-8) bytes at src, little-endian, put together in a register:
    // a copy into a zeroed uint64_t goes through the stack as several narrow
    // stores that the 8-byte load cannot forward from (a stall per vector).
    template <uint32_t N>
    __attribute__((always_inline)) inline uint64_t loadUnpackBytes(const uint8_t *src)
    {
        static_assert(N >= 1u && N <= 8u);
        if constexpr (N == 8u)
        {
            uint64_t v;
            std::memcpy(&v, src, 8);
            return v;
        }
        else if constexpr (N >= 4u)
        {
            uint32_t lo;
            std::memcpy(&lo, src, 4);
            if constexpr (N == 4u)
                return lo;
            else
                return static_cast<uint64_t>(lo) | (loadUnpackBytes<N - 4u>(src + 4) << 32);
        }
        else if constexpr (N >= 2u)
        {
            uint16_t lo;
            std::memcpy(&lo, src, 2);
            if constexpr (N == 2u)
                return lo;
            else
                return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(src[2]) << 16);
        }
        else
            return src[0];
    }

    // One UNPACK vector as four lanes; fields the format does not unpack keep
    // `old`, and a single component fills all four (as unpackLinear).
    template <uint32_t VN, uint32_t VL>
    __attribute__((always_inline)) inline __m128i decodeUnpackVector(const uint8_t *src, __m128i old, bool zeroExtend)
    {
        constexpr uint32_t components = VN + 1u;
        if constexpr (VL == 3u) // RGBA 5551 (VN == 3)
        {
            uint16_t packed;
            std::memcpy(&packed, src, sizeof(packed));
            return _mm_setr_epi32(static_cast<int>((packed & 0x1Fu) << 3), static_cast<int>(((packed >> 5) & 0x1Fu) << 3),
                                  static_cast<int>(((packed >> 10) & 0x1Fu) << 3), static_cast<int>(((packed >> 15) & 0x01u) << 7));
        }
        else
        {
            __m128i v;
            if constexpr (VL == 0u && components == 4u)
                v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src));
            else if constexpr (VL == 0u)
            {
                uint32_t raw[4] = {0u, 0u, 0u, 0u};
                std::memcpy(raw, src, components * 4u);
                v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(raw));
            }
            else
            {
                const uint64_t raw = loadUnpackBytes<components * (VL == 1u ? 2u : 1u)>(src);
                const __m128i packed = _mm_cvtsi64_si128(static_cast<long long>(raw));
                if constexpr (VL == 1u)
                    v = zeroExtend ? _mm_cvtepu16_epi32(packed) : _mm_cvtepi16_epi32(packed);
                else
                    v = zeroExtend ? _mm_cvtepu8_epi32(packed) : _mm_cvtepi8_epi32(packed);
            }
            if constexpr (components == 1u)
                return _mm_shuffle_epi32(v, 0);
            else if constexpr (components == 2u)
                return _mm_blend_epi16(old, v, 0x0F);
            else if constexpr (components == 3u)
                return _mm_blend_epi16(old, v, 0x3F);
            else
                return v;
        }
    }

    template <uint32_t VN, uint32_t VL, uint32_t Mode>
    void unpackMasked(uint8_t *vu, uint32_t vuAddr, const uint8_t *src, uint32_t count, uint32_t wl, bool zeroExtend,
                      const uint32_t *row, const uint32_t *col, uint32_t mask)
    {
        constexpr bool rgba5551 = VL == 3u && VN == 3u;
        constexpr uint32_t bytesPerVector = rgba5551 ? 2u : (VN + 1u) * (VL == 0u ? 4u : VL == 1u ? 2u : 1u);
        // Per write-cycle row: lanes taking the data, lanes keeping their value,
        // and the ROW / COL lanes, which do not change in these modes.
        __m128i takeData[4], keep[4], fixed[4];
        for (uint32_t r = 0; r < 4u; ++r)
        {
            alignas(16) uint32_t d[4], k[4], f[4];
            for (uint32_t field = 0; field < 4u; ++field)
            {
                const uint32_t spec = (mask >> ((r * 4u + field) * 2u)) & 3u;
                d[field] = spec == 0u ? ~0u : 0u;
                k[field] = spec == 3u ? ~0u : 0u;
                f[field] = spec == 1u ? row[field] : spec == 2u ? col[r] : 0u;
            }
            takeData[r] = _mm_load_si128(reinterpret_cast<const __m128i *>(d));
            keep[r] = _mm_load_si128(reinterpret_cast<const __m128i *>(k));
            fixed[r] = _mm_load_si128(reinterpret_cast<const __m128i *>(f));
        }
        const __m128i rowv = _mm_loadu_si128(reinterpret_cast<const __m128i *>(row));
        uint32_t cycle = 0u;
        for (uint32_t i = 0; i < count; ++i, src += bytesPerVector)
        {
            __m128i *dest = reinterpret_cast<__m128i *>(vu + ((vuAddr + i) & 0x3FFu) * 16u);
            const __m128i old = _mm_loadu_si128(dest);
            __m128i data = decodeUnpackVector<VN, VL>(src, old, zeroExtend);
            if constexpr (Mode == 1u && !rgba5551)
                data = _mm_add_epi32(data, rowv);
            const uint32_t r = cycle < 3u ? cycle : 3u;
            const __m128i result =
                _mm_or_si128(_mm_or_si128(_mm_and_si128(data, takeData[r]), _mm_and_si128(old, keep[r])), fixed[r]);
            _mm_storeu_si128(dest, result);
            if (++cycle == wl)
                cycle = 0u;
        }
    }

    using UnpackMaskedFn = void (*)(uint8_t *, uint32_t, const uint8_t *, uint32_t, uint32_t, bool, const uint32_t *,
                                    const uint32_t *, uint32_t);
    template <uint32_t Index>
    constexpr UnpackMaskedFn unpackMaskedAt()
    {
        constexpr uint32_t vn = Index & 3u, vl = (Index >> 2) & 3u, mode = Index >> 4;
        if constexpr ((vl == 3u && vn != 3u) || mode == 2u)
            return nullptr; // not a format, or difference mode (ROW changes per field): the general path
        else
            return &unpackMasked<vn, vl, mode == 3u ? 0u : mode>;
    }
    template <uint32_t... I>
    constexpr std::array<UnpackMaskedFn, sizeof...(I)> unpackMaskedTable(std::integer_sequence<uint32_t, I...>)
    {
        return {unpackMaskedAt<I>()...};
    }
    // Indexed by vn | vl << 2 | mode << 4.
    constexpr auto kUnpackMasked = unpackMaskedTable(std::make_integer_sequence<uint32_t, 64>{});

    // UNPACK with CL == WL, no STMOD mode, and one mask row for all vectors (no
    // mask, or WL == 1): nearly everything both games send (masked V2-8 and V3-16,
    // plain V4-5 and V3-8, about 45 vectors each). As unpackLinear and unpackMasked,
    // with everything that is the same for all vectors worked out before: per lane
    // the data, the old value or a fixed one (ROW, COL).
    struct UnpackLanes
    {
        __m128i take, keep, fixed;
    };
    template <uint32_t VN, uint32_t VL, bool ZeroExtend>
    __attribute__((always_inline)) inline void unpackRun(uint8_t *dest, const uint8_t *src, uint32_t count, const UnpackLanes &lanes)
    {
        constexpr uint32_t bytesPerVector = VL == 3u ? 2u : (VN + 1u) * (VL == 0u ? 4u : VL == 1u ? 2u : 1u);
        const __m128i take = lanes.take, keep = lanes.keep, fixed = lanes.fixed;
        const auto put = [&](uint32_t i, __m128i data) __attribute__((always_inline))
        {
            __m128i *at = reinterpret_cast<__m128i *>(dest + i * 16u);
            _mm_storeu_si128(at, _mm_or_si128(_mm_or_si128(_mm_and_si128(data, take), _mm_and_si128(_mm_loadu_si128(at), keep)), fixed));
        };
        uint32_t i = 0;
        if constexpr (VL == 3u) // RGBA 5551: four at a time, first to 8888
        {
            for (; i + 4u <= count; i += 4u)
            {
                const __m128i packed = _mm_cvtepu16_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(src + i * 2u)));
                const __m128i rgba = _mm_or_si128(
                    _mm_or_si128(_mm_and_si128(_mm_slli_epi32(packed, 3), _mm_set1_epi32(0xF8)),
                                 _mm_and_si128(_mm_slli_epi32(packed, 6), _mm_set1_epi32(0xF800))),
                    _mm_or_si128(_mm_and_si128(_mm_slli_epi32(packed, 9), _mm_set1_epi32(0xF80000)),
                                 _mm_and_si128(_mm_slli_epi32(packed, 16), _mm_set1_epi32(INT32_MIN))));
                put(i, _mm_cvtepu8_epi32(rgba));
                put(i + 1u, _mm_cvtepu8_epi32(_mm_srli_si128(rgba, 4)));
                put(i + 2u, _mm_cvtepu8_epi32(_mm_srli_si128(rgba, 8)));
                put(i + 3u, _mm_cvtepu8_epi32(_mm_srli_si128(rgba, 12)));
            }
        }
        else if constexpr (VL != 0u && VN != 0u)
        {
            // Whole loads, past the vector's end where a next one follows; the lanes
            // the format does not have are not taken.
            constexpr uint32_t loadBytes = VL == 1u ? 8u : 4u;
            for (; (i + 1u) * bytesPerVector + (loadBytes - bytesPerVector) <= count * bytesPerVector; ++i)
            {
                __m128i raw;
                if constexpr (VL == 1u)
                    raw = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(src + i * bytesPerVector));
                else
                {
                    int32_t bytes;
                    std::memcpy(&bytes, src + i * bytesPerVector, 4);
                    raw = _mm_cvtsi32_si128(bytes);
                }
                if constexpr (VL == 1u)
                    put(i, ZeroExtend ? _mm_cvtepu16_epi32(raw) : _mm_cvtepi16_epi32(raw));
                else
                    put(i, ZeroExtend ? _mm_cvtepu8_epi32(raw) : _mm_cvtepi8_epi32(raw));
            }
        }
        for (; i < count; ++i)
            put(i, decodeUnpackVector<VN, VL>(src + i * bytesPerVector, _mm_setzero_si128(), ZeroExtend));
    }
    template <uint32_t VN, uint32_t VL>
    void unpackSimple(uint8_t *vu, uint32_t vuAddr, const uint8_t *src, uint32_t count, uint32_t zeroExtend, uint32_t maskEnable, uint32_t mask,
                      const uint32_t *row, const uint32_t *col)
    {
        constexpr uint32_t bytesPerVector = VL == 3u ? 2u : (VN + 1u) * (VL == 0u ? 4u : VL == 1u ? 2u : 1u);
        // Lanes the format has (a single component fills all four).
        const __m128i has = VN == 1u ? _mm_setr_epi32(-1, -1, 0, 0) : VN == 2u ? _mm_setr_epi32(-1, -1, -1, 0) : _mm_set1_epi32(-1);
        UnpackLanes lanes{has, _mm_andnot_si128(has, _mm_set1_epi32(-1)), _mm_setzero_si128()};
        if (maskEnable != 0u)
        {
            // The first row's selector of each lane: 0 data, 1 ROW, 2 COL, 3 old value.
            const __m128i spec = _mm_and_si128(_mm_set1_epi32(static_cast<int>(mask)), _mm_setr_epi32(3, 3 << 2, 3 << 4, 3 << 6));
            const auto is = [&](int value) { return _mm_cmpeq_epi32(spec, _mm_setr_epi32(value, value << 2, value << 4, value << 6)); };
            const __m128i data = is(0);
            lanes.take = _mm_and_si128(data, has);
            lanes.keep = _mm_or_si128(is(3), _mm_andnot_si128(has, data));
            lanes.fixed = _mm_or_si128(_mm_and_si128(is(1), _mm_loadu_si128(reinterpret_cast<const __m128i *>(row))),
                                       _mm_and_si128(is(2), _mm_set1_epi32(static_cast<int>(col[0]))));
        }
        while (count != 0u) // twice when it wraps around the end of VU memory
        {
            const uint32_t run = std::min(count, 0x400u - vuAddr);
            if (zeroExtend != 0u && VL != 0u && VL != 3u)
                unpackRun<VN, VL, true>(vu + vuAddr * 16u, src, run, lanes);
            else
                unpackRun<VN, VL, false>(vu + vuAddr * 16u, src, run, lanes);
            src += run * bytesPerVector;
            count -= run;
            vuAddr = 0u;
        }
    }

    using UnpackSimpleFn = void (*)(uint8_t *, uint32_t, const uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, const uint32_t *, const uint32_t *);
    template <uint32_t Index>
    constexpr UnpackSimpleFn unpackSimpleAt()
    {
        constexpr uint32_t vn = Index & 3u, vl = Index >> 2;
        if constexpr (vl == 3u && vn != 3u)
            return nullptr; // not a format
        else
            return &unpackSimple<vn, vl>;
    }
    template <uint32_t... I>
    constexpr std::array<UnpackSimpleFn, sizeof...(I)> unpackSimpleTable(std::integer_sequence<uint32_t, I...>)
    {
        return {unpackSimpleAt<I>()...};
    }
    // Indexed by vn | vl << 2.
    constexpr auto kUnpackSimple = unpackSimpleTable(std::make_integer_sequence<uint32_t, 16>{});

    // V4-32 without a mask: the data as it is. A few vectors at a time, mostly: the
    // C library's memcpy costs more than they do.
    // (The attributes: or the compiler makes a memcpy of the loop.)
#if defined(__clang__)
    __attribute__((no_builtin("memcpy")))
#elif defined(__GNUC__)
    __attribute__((optimize("no-tree-loop-distribute-patterns")))
#endif
    void unpackCopy(uint8_t *vu, uint32_t vuAddr, const uint8_t *src, uint32_t count, uint32_t, uint32_t, uint32_t, const uint32_t *,
                    const uint32_t *)
    {
        while (count != 0u) // twice when it wraps around the end of VU memory
        {
            const uint32_t run = std::min(count, 0x400u - vuAddr);
            uint8_t *dest = vu + vuAddr * 16u;
            if (run > 32u)
                std::memcpy(dest, src, run * 16u);
            else
                for (uint32_t i = 0; i < run; ++i)
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(dest + i * 16u),
                                     _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i * 16u)));
            src += run * 16u;
            count -= run;
            vuAddr = 0u;
        }
    }

    // By the UNPACK's opcode bits (vl | vn << 2 | mask << 4): what writes it when
    // CL == WL and STMOD adds nothing, and the bytes a vector takes.
    struct UnpackKind
    {
        UnpackSimpleFn run;
        uint32_t bytesPerVector;
    };
    constexpr auto kUnpackKinds = []()
    {
        std::array<UnpackKind, 32> kinds{};
        for (uint32_t i = 0; i < kinds.size(); ++i)
        {
            const uint32_t vl = i & 3u, vn = (i >> 2) & 3u;
            kinds[i] = {kUnpackSimple[vn | (vl << 2)], vl == 3u ? 2u : (vn + 1u) * (4u >> vl)};
        }
        kinds[3u << 2].run = &unpackCopy;
        return kinds;
    }();

    // PS2X_VIF_UNPACK_STATS=1: VIF1 UNPACK commands and vectors by the path that
    // wrote them (0 copy, 1 linear, 2 general loop, 3 masked, 4 simple), format, mask, mode and write
    // cycle, every 1200 presented frames: which forms reach the general loop.
    const bool s_unpackStats = std::getenv("PS2X_VIF_UNPACK_STATS") != nullptr;
    void recordUnpackStats(uint32_t path, uint32_t vn, uint32_t vl, bool mask, uint32_t mode, uint32_t cl, uint32_t wl,
                           uint32_t vectors)
    {
        static std::mutex mutex;
        static std::map<uint64_t, std::pair<uint64_t, uint64_t>> counts;
        static uint64_t lastFrame = 0;
        std::lock_guard<std::mutex> lock(mutex);
        const uint64_t key = (static_cast<uint64_t>(path) << 40) | (static_cast<uint64_t>(vn) << 36) |
                             (static_cast<uint64_t>(vl) << 32) | (static_cast<uint64_t>(mask ? 1u : 0u) << 28) |
                             (static_cast<uint64_t>(mode) << 24) | (cl << 8) | wl;
        auto &entry = counts[key];
        ++entry.first;
        entry.second += vectors;
        const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        if (frame < lastFrame + 1200u)
            return;
        lastFrame = frame;
        std::vector<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> sorted(counts.begin(), counts.end());
        std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second.second > b.second.second; });
        std::fprintf(stderr, "[unpack] f=%llu\n", static_cast<unsigned long long>(frame));
        for (size_t i = 0; i < sorted.size() && i < 20u; ++i)
        {
            const uint64_t k = sorted[i].first;
            std::fprintf(stderr, "[unpack]   path=%u V%u-%u mask=%u mode=%u cl=%u wl=%u cmds=%llu vectors=%llu\n",
                         static_cast<unsigned>(k >> 40), static_cast<unsigned>((k >> 36) & 3u) + 1u,
                         32u >> ((k >> 32) & 3u), static_cast<unsigned>((k >> 28) & 1u), static_cast<unsigned>((k >> 24) & 3u),
                         static_cast<unsigned>((k >> 8) & 0xFFu), static_cast<unsigned>(k & 0xFFu),
                         static_cast<unsigned long long>(sorted[i].second.first),
                         static_cast<unsigned long long>(sorted[i].second.second));
        }
        counts.clear();
    }

    const bool s_linearUnpack = std::getenv("PS2X_VIF_GENERAL_UNPACK") == nullptr; // testing
    const bool s_simpleUnpack = s_linearUnpack && !s_unpackStats;

    constexpr uint8_t kGifFmtImage = 2u;

    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            offset += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            }
            else if (flg == 1u) // REGLIST, padded to a quadword
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 8ull;
                payloadBytes = (payloadBytes + 15ull) & ~15ull;
            }
            else if (flg == kGifFmtImage)
            {
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
                const uint64_t availableBytes = sizeBytes - offset;
                if (payloadBytes > availableBytes)
                {
                    return static_cast<uint32_t>((payloadBytes - availableBytes) / 16ull);
                }
            }
            else
            {
                return 0u;
            }

            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
                return 0u;
            offset += static_cast<uint32_t>(payloadBytes);
        }

        return 0u;
    }
}

namespace
{
    // PS2X_VU_LAYOUT_LOG=<file>: every distinct microcode upload (unit, VU address,
    // bytes), for building a game's VU layout table - which parts of its ELF it
    // uploads where - so a build can compile the programs straight from the disc.
    // Developer tool; off unless the variable is set.
    void logMicrocodeUpload(uint32_t unit, uint32_t destAddr, const uint8_t *bytes, uint32_t length)
    {
        static const char *s_path = std::getenv("PS2X_VU_LAYOUT_LOG");
        if (s_path == nullptr || length == 0u)
            return;
        static std::mutex s_mutex;
        static std::set<std::tuple<uint32_t, uint32_t, uint64_t>> s_seen;
        static FILE *s_file = std::fopen(s_path, "ab");
        uint64_t hash = 1469598103934665603ull;
        for (uint32_t i = 0; i < length; ++i)
            hash = (hash ^ bytes[i]) * 1099511628211ull;
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_file == nullptr || !s_seen.insert({unit, destAddr, hash}).second)
            return;
        const uint32_t header[4] = {0x594C5556u /* 'VULY' */, unit, destAddr, length};
        std::fwrite(header, sizeof(header), 1, s_file);
        std::fwrite(bytes, 1, length, s_file);
        std::fflush(s_file);
    }
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr = static_cast<uint32_t>(imm & 0x1FFu) * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            uint32_t copyBytes = 0u;
            if (m_vu0Code && destAddr < PS2_VU0_CODE_SIZE && mpgBytes > 0u)
            {
                copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU0_CODE_SIZE)
                    copyBytes = PS2_VU0_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    std::memcpy(m_vu0Code + destAddr, data + pos, copyBytes);
                    markVU0CodeModified();
                    logMicrocodeUpload(0u, destAddr, data + pos, copyBytes);
                }
            }

            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                // writeIndex % wl and writeIndex / wl, kept as counters (a division
                // per vector otherwise).
                uint32_t cyclePos = wl - 1u, cycleBlock = ~0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    if (++cyclePos == wl)
                    {
                        cyclePos = 0u;
                        ++cycleBlock;
                    }
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + cycleBlock * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

extern std::atomic<uint64_t> g_vu1ExecNs;
extern std::atomic<uint64_t> g_vu1ExecCalls;
// Unpack shape, for the same PS2X_VU1_TIMERS report: how many VIF commands the
// stream carries and how much of it arrives split across calls (the carry path
// concatenates, which copies the whole payload again).
extern std::atomic<uint64_t> g_vif1Commands;
extern std::atomic<uint64_t> g_vif1OpcodeCounts[128];
extern std::atomic<uint64_t> g_vif1CarryBytes;
extern std::atomic<uint64_t> g_vif1CarryCalls;

namespace
{
    const bool s_vu1Timer = std::getenv("PS2X_VU1_TIMERS") != nullptr;
    bool vu1TimerOn()
    {
        return s_vu1Timer;
    }

    void vu1TimerAdd(const std::chrono::steady_clock::time_point &begin)
    {
        const auto end = std::chrono::steady_clock::now();
        g_vu1ExecNs.fetch_add(
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count()),
            std::memory_order_relaxed);
        g_vu1ExecCalls.fetch_add(1u, std::memory_order_relaxed);
    }
}

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    // VIF1 is a FIFO stream: a command's payload may arrive in later DMA blocks or
    // later 128-bit FIFO writes. Keep an incomplete trailing command and resume it
    // when more data arrives, instead of dropping its payload and then decoding
    // that payload as VIFcodes (which desynchronizes everything after it).
    std::vector<uint8_t> &carry = m_vif1Carry;
    std::vector<uint8_t> joined;
    const uint8_t *rest = nullptr; // while reading `joined`: the new data itself,
    uint32_t restBytes = 0u;       // which follows `carried` bytes of the old
    uint32_t carried = 0u;
    // Only the VIFcode was held back and its payload starts here: the usual case
    // for a texture or vertex block that is a piece of its own
    // (PendingTransfer::pieces). Nothing needs joining.
    uint32_t heldCommand = 0u;
    bool commandHeld = false;
    if (carry.size() == 4u && sizeBytes >= 4u)
    {
        std::memcpy(&heldCommand, carry.data(), 4u);
        commandHeld = true;
        carry.clear();
    }
    else if (!carry.empty())
    {
        if (vu1TimerOn())
        {
            g_vif1CarryBytes.fetch_add(carry.size() + sizeBytes, std::memory_order_relaxed);
            g_vif1CarryCalls.fetch_add(1u, std::memory_order_relaxed);
        }
        // Join no more than the command can need: the rest is read in place, and
        // Vif1Parallel can cut its tasks there (it cannot inside this buffer).
        uint32_t take = sizeBytes;
        if (carry.size() >= 4u)
        {
            uint32_t cmd;
            std::memcpy(&cmd, carry.data(), 4u);
            const uint32_t opcode = (cmd >> 24) & 0x7Fu;
            const size_t longest = (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
                                       ? 4u + ((cmd & 0xFFFFu) != 0u ? cmd & 0xFFFFu : 65536u) * 16u
                                       : 4u + 256u * 16u; // UNPACK: 256 vectors of 16 bytes; MPG: half that
            if (carry.size() < longest)
                take = static_cast<uint32_t>(std::min<size_t>(sizeBytes, longest - carry.size()));
        }
        carried = static_cast<uint32_t>(carry.size());
        joined.reserve(carry.size() + take);
        joined.insert(joined.end(), carry.begin(), carry.end());
        joined.insert(joined.end(), data, data + take);
        carry.clear();
        rest = data;
        restBytes = sizeBytes;
        data = joined.data();
        sizeBytes = static_cast<uint32_t>(joined.size());
    }
    constexpr size_t kMaxVif1Carry = 4u * 1024u * 1024u;
    bool firstHeld = false; // the command under way is the held one
    auto deferFrom = [&](uint32_t commandStart)
    {
        if (sizeBytes - commandStart > kMaxVif1Carry)
            return;
        carry.clear();
        if (firstHeld)
            carry.insert(carry.end(), reinterpret_cast<const uint8_t *>(&heldCommand),
                         reinterpret_cast<const uint8_t *>(&heldCommand) + 4u);
        carry.insert(carry.end(), data + commandStart, data + sizeBytes);
    };

    uint32_t pos = 0;

    while (true)
    {
        if (rest != nullptr && pos >= carried)
        {
            data = rest;
            sizeBytes = restBytes;
            pos -= carried;
            rest = nullptr;
        }
        if (pos + 4 > sizeBytes)
            break;
        const uint32_t commandStart = pos;
        if (vu1TimerOn())
            g_vif1Commands.fetch_add(1u, std::memory_order_relaxed);

        uint32_t cmd;
        firstHeld = commandHeld;
        if (commandHeld)
        {
            cmd = heldCommand;
            commandHeld = false;
        }
        else
        {
            memcpy(&cmd, data + pos, 4);
            pos += 4;
        }

        uint8_t opcode = (cmd >> 24) & 0x7F;
        if (vu1TimerOn())
            g_vif1OpcodeCounts[opcode].fetch_add(1u, std::memory_order_relaxed);
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq)
            vif1_regs.stat |= (1u << 11); // INT

        if ((opcode & 0x60u) == 0x60u && s_simpleUnpack)
        {
            // Nearly every UNPACK the games send, and those are most of the
            // commands. The others go the long way below.
            const UnpackKind kind = kUnpackKinds[opcode & 0x1Fu];
            const uint32_t cl = vif1_regs.cycle & 0xFFu, wl = (vif1_regs.cycle >> 8) & 0xFFu;
            const uint32_t mode = vif1_regs.mode & 3u;
            // (Not a bool: kept on the stack in one byte and read back as four, it
            // held up this thread until every write before it had reached the cache.)
            const uint32_t maskEnable = opcode & 0x10u;
            const uint32_t vectors = ((num - 1u) & 0xFFu) + 1u; // 0: 256
            const uint32_t bytes = (vectors * kind.bytesPerVector + 3u) & ~3u;
            if (kind.run != nullptr && cl == wl && (mode == 0u || mode == 3u) && (maskEnable == 0u || wl <= 1u) &&
                bytes <= sizeBytes - pos && m_vu1Data) [[likely]]
            {
                const uint32_t base = (imm & 0x8000u) != 0u ? vif1_regs.tops : 0u;
                if (m_vif1Front != nullptr)
                    m_vif1Front->wrote((imm + base) & 0x3FFu, vectors, cl, wl);
                kind.run(m_vu1Data, (imm + base) & 0x3FFu, data + pos, vectors, imm & 0x4000u, maskEnable,
                         vif1_regs.mask, vif1_regs.row, vif1_regs.col);
                pos += bytes;
                continue;
            }
        }

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked)
                requestPath3Unmask();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;
            if (m_vif1Front != nullptr)
                m_vif1Front->beforeProgram(startPC, data + commandStart);

            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vif1Front != nullptr)
                m_vif1Front->program(startPC, runTop, runItop);
            else if (m_vu1MscalCallback)
            {
                // PS2X_VU1_TIMERS: the program run is the bulk of this phase;
                // the worker's report separates it from the unpacking.
                if (vu1TimerOn())
                {
                    const auto begin = std::chrono::steady_clock::now();
                    m_vu1MscalCallback(startPC, runTop, runItop);
                    vu1TimerAdd(begin);
                }
                else
                    m_vu1MscalCallback(startPC, runTop, runItop);
            }
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscntCallback)
            {
                if (vu1TimerOn())
                {
                    const auto begin = std::chrono::steady_clock::now();
                    m_vu1MscntCallback(runTop, runItop);
                    vu1TimerAdd(begin);
                }
                else
                    m_vu1MscntCallback(runTop, runItop);
            }
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
            {
                deferFrom(commandStart);
                return;
            }
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            vif1_regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
            {
                deferFrom(commandStart);
                return;
            }
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
            {
                deferFrom(commandStart);
                return;
            }
            std::memcpy(vif1_regs.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            uint32_t destAddr = (uint32_t)imm * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (pos + mpgBytes > sizeBytes)
            {
                deferFrom(commandStart);
                return;
            }
            if (m_vu1Code && destAddr < PS2_VU1_CODE_SIZE && mpgBytes > 0)
            {
                uint32_t copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU1_CODE_SIZE)
                    copyBytes = PS2_VU1_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    // The games send the same few overlays over and over: the
                    // compiled-program lookups stay valid when nothing changes.
                    if (std::memcmp(m_vu1Code + destAddr, data + pos, copyBytes) != 0)
                    {
                        std::memcpy(m_vu1Code + destAddr, data + pos, copyBytes);
                        markVU1CodeModified();
                    }
                    logMicrocodeUpload(1u, destAddr, data + pos, copyBytes);
                }
            }
            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (qwCount > availableQw)
            {
                deferFrom(commandStart);
                return;
            }

            const uint32_t directHl = opcode - VIF_DIRECT; // not a bool: see maskEnable above
            const uint8_t *payload = data + pos;
            uint32_t payloadQw = qwCount;

            // A GIF IMAGE transfer can span several DIRECT commands: its remaining pixel
            // qwords arrive as the payload of the following DIRECT/DIRECTHL VIFcodes,
            // never as raw VIF stream data.
            if (m_vif1PendingPath2ImageQwc != 0u)
            {
                const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingPath2ImageQwc, payloadQw);
                submitGifImage(payload, chunkQw * 16u, m_vif1PendingPath2ImageQwc == chunkQw, m_vif1PendingPath2DirectHl);
                m_vif1PendingPath2ImageQwc -= chunkQw;
                if (m_vif1PendingPath2ImageQwc == 0u)
                    m_vif1PendingPath2DirectHl = false;
                payload += static_cast<size_t>(chunkQw) * 16u;
                payloadQw -= chunkQw;
            }

            if (payloadQw > 0)
            {
                submitGifPacket(GifPathId::Path2, payload, payloadQw * 16, true, directHl != 0u);

                const uint32_t pendingImageQw = pendingGifImageQwc(payload, payloadQw * 16u);
                if (pendingImageQw != 0u)
                {
                    m_vif1PendingPath2ImageQwc = pendingImageQw;
                    m_vif1PendingPath2DirectHl = directHl != 0u;
                }
            }

            pos += qwCount * 16;
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;
            if (pos + totalBytes > sizeBytes)
            {
                deferFrom(commandStart);
                return;
            }

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;


            if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                if (m_vif1Front != nullptr)
                    m_vif1Front->wrote(vuAddr, writeVectorCount, cl, wl);
                // V4-32 with no masking and no row/col mode is a pure copy and is
                // the vertex-data workhorse. The per-vector loop below reads each
                // destination lane (only to preserve masked fields, which are off
                // here) and writes 16 bytes per vector; copy the whole run in at
                // most two pieces instead, splitting at the 4 KiB VU-address wrap.
                // Not in skip mode (CL > WL): that leaves vectors between untouched.
                const uint32_t writeMode = vif1_regs.mode & 3u;
                if (vl == 0u && components == 4 && !maskEnable && cl == wl && (writeMode == 0u || writeMode == 3u) &&
                    totalBytes == writeVectorCount * 16u)
                {
                    if (s_unpackStats)
                        recordUnpackStats(0u, vn, vl, maskEnable, writeMode, cl, wl, writeVectorCount);
                    const uint8_t *copySrc = data + pos;
                    const uint32_t firstVectors = std::min<uint32_t>(writeVectorCount, 0x400u - vuAddr);
                    std::memcpy(m_vu1Data + static_cast<size_t>(vuAddr) * 16u, copySrc,
                                static_cast<size_t>(firstVectors) * 16u);
                    if (writeVectorCount > firstVectors)
                        std::memcpy(m_vu1Data, copySrc + static_cast<size_t>(firstVectors) * 16u,
                                    static_cast<size_t>(writeVectorCount - firstVectors) * 16u);
                    pos += totalBytes;
                    continue;
                }
                if (cl == wl && (writeMode == 0u || writeMode == 3u) && (!maskEnable || wl == 1u) && s_linearUnpack)
                {
                    if (const UnpackSimpleFn unpack = kUnpackSimple[vn | (vl << 2)])
                    {
                        if (s_unpackStats)
                            recordUnpackStats(4u, vn, vl, maskEnable, writeMode, cl, wl, writeVectorCount);
                        unpack(m_vu1Data, vuAddr, data + pos, writeVectorCount, zeroExtend, maskEnable, vif1_regs.mask, vif1_regs.row,
                               vif1_regs.col);
                        pos += totalBytes;
                        continue;
                    }
                }
                if (!maskEnable && cl == wl && s_linearUnpack)
                {
                    if (const UnpackLinearFn unpack = kUnpackLinear[vn | (vl << 2) | (writeMode << 4)])
                    {
                        if (s_unpackStats)
                            recordUnpackStats(1u, vn, vl, maskEnable, writeMode, cl, wl, writeVectorCount);
                        unpack(m_vu1Data, vuAddr, data + pos, writeVectorCount, zeroExtend, vif1_regs.row);
                        pos += totalBytes;
                        continue;
                    }
                }
                if (maskEnable && cl == wl && s_linearUnpack)
                {
                    if (const UnpackMaskedFn unpack = kUnpackMasked[vn | (vl << 2) | (writeMode << 4)])
                    {
                        if (s_unpackStats)
                            recordUnpackStats(3u, vn, vl, maskEnable, writeMode, cl, wl, writeVectorCount);
                        unpack(m_vu1Data, vuAddr, data + pos, writeVectorCount, wl, zeroExtend, vif1_regs.row, vif1_regs.col,
                               vif1_regs.mask);
                        pos += totalBytes;
                        continue;
                    }
                }
                if (s_unpackStats)
                    recordUnpackStats(2u, vn, vl, maskEnable, writeMode, cl, wl, writeVectorCount);
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                // writeIndex % wl and writeIndex / wl, kept as counters: this loop
                // runs per vector, and the division fed the destination address.
                uint32_t cyclePos = wl - 1u, cycleBlock = ~0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    if (++cyclePos == wl)
                    {
                        cyclePos = 0u;
                        ++cycleBlock;
                    }
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (vuAddr + cycleBlock * cl + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
                    uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl == 0u)
                    {
                        if (components == 1)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec, sizeof(scalar));
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint32_t scalar = 0;
                                std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                                decompressed[c] = scalar;
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 1)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec, sizeof(raw));
                            const uint32_t scalar = extend16(raw);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                                decompressed[c] = extend16(raw);
                            }
                        }
                    }
                    else if (vl == 2u)
                    {
                        if (components == 1)
                        {
                            const uint32_t scalar = extend8(srcVec[0]);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                decompressed[c] = extend8(srcVec[c]);
                            }
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5 (RGBA 5551): each 5-bit channel expands to 8 bits (<<3),
                        // alpha to bit 7 (<<7), as the VIF does.
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        decompressed[0] = (packed & 0x1Fu) << 3;
                        decompressed[1] = ((packed >> 5) & 0x1Fu) << 3;
                        decompressed[2] = ((packed >> 10) & 0x1Fu) << 3;
                        decompressed[3] = ((packed >> 15) & 0x01u) << 7;
                    }
                    else
                    {
                        handledFormat = false;
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (canAdd && (mode == 1u || mode == 2u))
                                {
                                    writeVal = writeVal + vif1_regs.row[field];
                                    if (mode == 2u)
                                        vif1_regs.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
            }
            pos += totalBytes;

            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            continue;
        }
    }
}
