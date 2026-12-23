#include <mutex>
#include <array>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <tmmintrin.h> // SSSE3 (byte shuffles)
#endif

#include "runtime/gs/ps2_gs_memory.h"

namespace GSMem
{
    using C32Traits  = PixelStorageTraits<C32>;
    using Z32Traits  = PixelStorageTraits<Z32>;
    using C16Traits  = PixelStorageTraits<C16>;
    using C16STraits = PixelStorageTraits<C16S>;
    using Z16Traits  = PixelStorageTraits<Z16>;
    using Z16STraits = PixelStorageTraits<Z16S>;
    using P8Traits   = PixelStorageTraits<P8>;
    using P4Traits   = PixelStorageTraits<P4>;

    using C32PageLookupTable    = C32Traits::PageLookupTableT;
    using C32BlockLookupTableT  = C32Traits::BlockLookupTableT;
    using Z32PageLookupTableT = Z32Traits::PageLookupTableT;
    using Z32BlockLookupTableT = Z32Traits::BlockLookupTableT;

    // column table is shared
    using C32ColumnLookupTableT = C32Traits::ColumnLookupTableT;

    using C16PageLookupTable   = C16Traits::PageLookupTableT;
    using C16BlockLookupTable  = C16Traits::BlockLookupTableT;
    using Z16PageLookupTable   = Z16Traits::PageLookupTableT;
    using Z16BlockLookupTable  = Z16Traits::BlockLookupTableT;

    using C16SPageLookupTable  = C16STraits::PageLookupTableT;
    using C16SBlockLookupTable = C16STraits::BlockLookupTableT;
    using Z16SPageLookupTable  = Z16STraits::PageLookupTableT;
    using Z16SBlockLookupTable = Z16STraits::BlockLookupTableT;

    // column table is shared
    using C16ColumnLookupTable = C16Traits::ColumnLookupTableT;

    using P8PageLookupTable   = P8Traits::PageLookupTableT;
    using P8BlockLookupTable  = P8Traits::BlockLookupTableT;
    using P8ColumnLookupTable = P8Traits::ColumnLookupTableT;

    using P4PageLookupTable   = P4Traits::PageLookupTableT;
    using P4BlockLookupTable  = P4Traits::BlockLookupTableT;
    using P4ColumnLookupTable = P4Traits::ColumnLookupTableT;

    static constexpr C32BlockLookupTableT BlockTableC32
    {{
        {  0,  1,  4,  5, 16, 17, 20, 21 },
        {  2,  3,  6,  7, 18, 19, 22, 23 },
        {  8,  9, 12, 13, 24, 25, 28, 29 },
        { 10, 11, 14, 15, 26, 27, 30, 31 }
    }};

    static constexpr Z32BlockLookupTableT BlockTableZ32
    {{
        { 24, 25, 28, 29,  8,  9, 12, 13 },
        { 26, 27, 30, 31, 10, 11, 14, 15 },
        { 16, 17, 20, 21,  0,  1,  4,  5 },
        { 18, 19, 22, 23,  2,  3,  6,  7 }
    }};

    static constexpr C16BlockLookupTable BlockTableC16
    {{
        {  0,  2,  8, 10 },
        {  1,  3,  9, 11 },
        {  4,  6, 12, 14 },
        {  5,  7, 13, 15 },
        { 16, 18, 24, 26 },
        { 17, 19, 25, 27 },
        { 20, 22, 28, 30 },
        { 21, 23, 29, 31 }
    }};

    static constexpr C16SBlockLookupTable BlockTableC16S
    {{
        {  0,  2, 16, 18 },
        {  1,  3, 17, 19 },
        {  8, 10, 24, 26 },
        {  9, 11, 25, 27 },
        {  4,  6, 20, 22 },
        {  5,  7, 21, 23 },
        { 12, 14, 28, 30 },
        { 13, 15, 29, 31 }
    }};

    static constexpr Z16BlockLookupTable BlockTableZ16
    {{
        { 24, 26, 16, 18 },
        { 25, 27, 17, 19 },
        { 28, 30, 20, 22 },
        { 29, 31, 21, 23 },
        {  8, 10,  0,  2 },
        {  9, 11,  1,  3 },
        { 12, 14,  4,  6 },
        { 13, 15,  5,  7 }
    }};

    static constexpr Z16SBlockLookupTable BlockTableZ16S
    {{
        { 24, 26,  8, 10 },
        { 25, 27,  9, 11 },
        { 16, 18,  0,  2 },
        { 17, 19,  1,  3 },
        { 28, 30, 12, 14 },
        { 29, 31, 13, 15 },
        { 20, 22,  4,  6 },
        { 21, 23,  5,  7 }
    }};

    static constexpr P8BlockLookupTable BlockTableP8
    {{
        {  0,  1,  4,  5, 16, 17, 20, 21},
        {  2,  3,  6,  7, 18, 19, 22, 23},
        {  8,  9, 12, 13, 24, 25, 28, 29},
        { 10, 11, 14, 15, 26, 27, 30, 31}
    }};

    static constexpr P4BlockLookupTable BlockTableP4
    {{
        {  0,  2,  8, 10 },
        {  1,  3,  9, 11 },
        {  4,  6, 12, 14 },
        {  5,  7, 13, 15 },
        { 16, 18, 24, 26 },
        { 17, 19, 25, 27 },
        { 20, 22, 28, 30 },
        { 21, 23, 29, 31 }
    }};

    // column layout is shared between c32 and z32
    static constexpr C32ColumnLookupTableT ColumnTable32
    {{
        {  0,  1,  4,  5,  8,  9, 12, 13 },
        {  2,  3,  6,  7, 10, 11, 14, 15 },
        { 16, 17, 20, 21, 24, 25, 28, 29 },
        { 18, 19, 22, 23, 26, 27, 30, 31 },
        { 32, 33, 36, 37, 40, 41, 44, 45 },
        { 34, 35, 38, 39, 42, 43, 46, 47 },
        { 48, 49, 52, 53, 56, 57, 60, 61 },
        { 50, 51, 54, 55, 58, 59, 62, 63 },
    }};

    static constexpr C16ColumnLookupTable ColumnTable16
    {{
        {   0,   2,   8,  10,  16,  18,  24,  26,   1,   3,   9,  11,  17,  19,  25,  27 },
        {   4,   6,  12,  14,  20,  22,  28,  30,   5,   7,  13,  15,  21,  23,  29,  31 },
        {  32,  34,  40,  42,  48,  50,  56,  58,  33,  35,  41,  43,  49,  51,  57,  59 },
        {  36,  38,  44,  46,  52,  54,  60,  62,  37,  39,  45,  47,  53,  55,  61,  63 },
        {  64,  66,  72,  74,  80,  82,  88,  90,  65,  67,  73,  75,  81,  83,  89,  91 },
        {  68,  70,  76,  78,  84,  86,  92,  94,  69,  71,  77,  79,  85,  87,  93,  95 },
        {  96,  98, 104, 106, 112, 114, 120, 122,  97,  99, 105, 107, 113, 115, 121, 123 },
        { 100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127 }
    }};

    static constexpr P8ColumnLookupTable ColumnTable8
    {{
        {   0,   4,  16,  20,  32,  36,  48,  52,   2,   6,  18,  22,  34,  38,  50,  54 },
        {   8,  12,  24,  28,  40,  44,  56,  60,  10,  14,  26,  30,  42,  46,  58,  62 },
        {  33,  37,  49,  53,   1,   5,  17,  21,  35,  39,  51,  55,   3,   7,  19,  23 },
        {  41,  45,  57,  61,   9,  13,  25,  29,  43,  47,  59,  63,  11,  15,  27,  31 },
        {  96, 100, 112, 116,  64,  68,  80,  84,  98, 102, 114, 118,  66,  70,  82,  86 },
        { 104, 108, 120, 124,  72,  76,  88,  92, 106, 110, 122, 126,  74,  78,  90,  94 },
        {  65,  69,  81,  85,  97, 101, 113, 117,  67,  71,  83,  87,  99, 103, 115, 119 },
        {  73,  77,  89,  93, 105, 109, 121, 125,  75,  79,  91,  95, 107, 111, 123, 127 },
        { 128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182 },
        { 136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190 },
        { 161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151 },
        { 169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159 },
        { 224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214 },
        { 232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222 },
        { 193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247 },
        { 201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255 }
    }};

    static constexpr P4ColumnLookupTable ColumnTable4
    {{
        {   0,   8,  32,  40,  64,  72,  96, 104,   2,  10,  34,  42,  66,  74,  98, 106,   4,  12,  36,  44,  68,  76, 100, 108,   6,  14,  38,  46,  70,  78, 102, 110 },
        {  16,  24,  48,  56,  80,  88, 112, 120,  18,  26,  50,  58,  82,  90, 114, 122,  20,  28,  52,  60,  84,  92, 116, 124,  22,  30,  54,  62,  86,  94, 118, 126 },
        {  65,  73,  97, 105,   1,   9,  33,  41,  67,  75,  99, 107,   3,  11,  35,  43,  69,  77, 101, 109,   5,  13,  37,  45,  71,  79, 103, 111,   7,  15,  39,  47 },
        {  81,  89, 113, 121,  17,  25,  49,  57,  83,  91, 115, 123,  19,  27,  51,  59,  85,  93, 117, 125,  21,  29,  53,  61,  87,  95, 119, 127,  23,  31,  55,  63 },
        { 192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170, 196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174 },
        { 208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186, 212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190 },
        { 129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235, 133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239 },
        { 145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251, 149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255 },
        { 256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362, 260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366 },
        { 272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378, 276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382 },
        { 321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299, 325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303 },
        { 337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315, 341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319 },
        { 448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426, 452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430 },
        { 464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442, 468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446 },
        { 385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491, 389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495 },
        { 401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507, 405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511 },
    }};

    // this is going to be massive (an entire page of addess lookups)
    static C32PageLookupTable  PageTableC32{ };
    static Z32PageLookupTableT PageTableZ32{ };
    static C16PageLookupTable  PageTableC16{ };
    static C16SPageLookupTable PageTableC16S{ };
    static Z16PageLookupTable  PageTableZ16{ };
    static Z16SPageLookupTable PageTableZ16S{ };
    static P8PageLookupTable   PageTableP8{ };
    static P4PageLookupTable   PageTableP4{ };

    void EnsureLookupTables()
    {
        static std::once_flag once;
        std::call_once(once, []() { InitLookupTables(); });
    }

    void InitLookupTables()
    {
        // 32 bit
        PixelStorageTraits<C32>::InitPageLookupTable(PageTableC32, BlockTableC32, ColumnTable32);
        PixelStorageTraits<Z32>::InitPageLookupTable(PageTableZ32, BlockTableZ32, ColumnTable32);

        // 16 bit
        PixelStorageTraits<C16>::InitPageLookupTable(PageTableC16, BlockTableC16, ColumnTable16);
        PixelStorageTraits<C16S>::InitPageLookupTable(PageTableC16S, BlockTableC16S, ColumnTable16);
        PixelStorageTraits<Z16>::InitPageLookupTable(PageTableZ16, BlockTableZ16, ColumnTable16);
        PixelStorageTraits<Z16S>::InitPageLookupTable(PageTableZ16S, BlockTableZ16S, ColumnTable16);

        // 8 bit
        PixelStorageTraits<P8>::InitPageLookupTable(PageTableP8, BlockTableP8, ColumnTable8);

        // 4 bit
        PixelStorageTraits<P4>::InitPageLookupTable(PageTableP4, BlockTableP4, ColumnTable4);
    }

    template <PixelStorageMode P, typename Table>
    static u32 PixelByteAddressT(const Table& table, u32 bp, u32 bw, u32 x, u32 y)
    {
        const u32 pixel = PixelStorageTraits<P>::Address(table, bp, bw, x, y);
        return static_cast<u32>((static_cast<u64>(pixel) * UnpackedBitWidth(P) / 8u) & (MEMORY_SIZE - 1u));
    }

    u32 PixelByteAddress(u32 psm, u32 bp, u32 bw, u32 x, u32 y)
    {
        switch (static_cast<PixelStorageMode>(psm & 0x3Fu))
        {
        case C32: return PixelByteAddressT<C32>(PageTableC32, bp, bw, x, y);
        case C24: return PixelByteAddressT<C24>(PageTableC32, bp, bw, x, y);
        case C16: return PixelByteAddressT<C16>(PageTableC16, bp, bw, x, y);
        case C16S: return PixelByteAddressT<C16S>(PageTableC16S, bp, bw, x, y);
        case P8: return PixelByteAddressT<P8>(PageTableP8, bp, bw, x, y);
        case P4: return PixelByteAddressT<P4>(PageTableP4, bp, bw, x, y);
        case P8H: return PixelByteAddressT<P8H>(PageTableC32, bp, bw, x, y);
        case P4HL: return PixelByteAddressT<P4HL>(PageTableC32, bp, bw, x, y);
        case P4HH: return PixelByteAddressT<P4HH>(PageTableC32, bp, bw, x, y);
        case Z32: return PixelByteAddressT<Z32>(PageTableZ32, bp, bw, x, y);
        case Z24: return PixelByteAddressT<Z24>(PageTableZ32, bp, bw, x, y);
        case Z16: return PixelByteAddressT<Z16>(PageTableZ16, bp, bw, x, y);
        case Z16S: return PixelByteAddressT<Z16S>(PageTableZ16S, bp, bw, x, y);
        default: return 0u;
        }
    }

    u32 ReadTexture(TexturePageCache& cache, const u8* data, u32 psm, u32 bp, u32 bw, u32 x, u32 y)
    {
        switch (static_cast<PixelStorageMode>(psm & 0x3Fu))
        {
        case C32:
            return PixelStorageTraits<C32>::Read(PageTableC32, data, bp, bw, x, y, &cache);
        case C24:
            return PixelStorageTraits<C24>::Read(PageTableC32, data, bp, bw, x, y, &cache);
        case C16:
            return PixelStorageTraits<C16>::Read(PageTableC16, data, bp, bw, x, y, &cache);
        case C16S:
            return PixelStorageTraits<C16S>::Read(PageTableC16S, data, bp, bw, x, y, &cache);
        case P8:
            return PixelStorageTraits<P8>::Read(PageTableP8, data, bp, bw, x, y, &cache);
        case P4:
            return PixelStorageTraits<P4>::Read(PageTableP4, data, bp, bw, x, y, &cache);
        case P8H:
            return PixelStorageTraits<P8H>::Read(PageTableC32, data, bp, bw, x, y, &cache);
        case P4HL:
            return PixelStorageTraits<P4HL>::Read(PageTableC32, data, bp, bw, x, y, &cache);
        case P4HH:
            return PixelStorageTraits<P4HH>::Read(PageTableC32, data, bp, bw, x, y, &cache);
        case Z32:
            return PixelStorageTraits<Z32>::Read(PageTableZ32, data, bp, bw, x, y, &cache);
        case Z24:
            return PixelStorageTraits<Z24>::Read(PageTableZ32, data, bp, bw, x, y, &cache);
        case Z16:
            return PixelStorageTraits<Z16>::Read(PageTableZ16, data, bp, bw, x, y, &cache);
        case Z16S:
            return PixelStorageTraits<Z16S>::Read(PageTableZ16S, data, bp, bw, x, y, &cache);
        default:
            return 0u;
        }
    }

    void WriteCT32(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<C32>::Write(PageTableC32, data, bp, bw, x, y, value);
    }

    void WriteCT24(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<C24>::Write(PageTableC32, data, bp, bw, x, y, value);
    }

    void WriteZ32(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<Z32>::Write(PageTableZ32, data, bp, bw, x, y, value);
    }

    void WriteZ24(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<Z24>::Write(PageTableZ32, data, bp, bw, x, y, value);
    }

    void WriteCT16(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<C16>::Write(PageTableC16, data, bp, bw, x, y, value);
    }

    void WriteCT16S(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<C16S>::Write(PageTableC16S, data, bp, bw, x, y, value);
    }

    void WriteZ16(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<Z16>::Write(PageTableZ16, data, bp, bw, x, y, value);
    }

    void WriteZ16S(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<Z16S>::Write(PageTableZ16S, data, bp, bw, x, y, value);
    }

    void WriteP8(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<P8>::Write(PageTableP8, data, bp, bw, x, y, value);
    }

    void WriteP8H(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<P8H>::Write(PageTableC32, data, bp, bw, x, y, value);
    }

    void WriteP4(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<P4>::Write(PageTableP4, data, bp, bw, x, y, value);
    }

    void WriteP4HL(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<P4HL>::Write(PageTableC32, data, bp, bw, x, y, value);
    }

    void WriteP4HH(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        PixelStorageTraits<P4HH>::Write(PageTableC32, data, bp, bw, x, y, value);
    }

    template <PixelStorageMode P, typename Table>
    static void WriteRowT(const Table& table, u8* data, u32 bp, u32 bw, u32 x, u32 y, const u32* values, u32 count)
    {
        for (u32 i = 0; i < count; ++i)
            PixelStorageTraits<P>::Write(table, data, bp, bw, x + i, y,
                                         static_cast<typename PixelStorageTraits<P>::PackedT>(values[i]));
    }

    bool WriteRow(u32 psm, u8* data, u32 bp, u32 bw, u32 x, u32 y, const u32* values, u32 count)
    {
        switch (static_cast<PixelStorageMode>(psm & 0x3Fu))
        {
        case C32: WriteRowT<C32>(PageTableC32, data, bp, bw, x, y, values, count); return true;
        case C24: WriteRowT<C24>(PageTableC32, data, bp, bw, x, y, values, count); return true;
        case C16: WriteRowT<C16>(PageTableC16, data, bp, bw, x, y, values, count); return true;
        case C16S: WriteRowT<C16S>(PageTableC16S, data, bp, bw, x, y, values, count); return true;
        case P8: WriteRowT<P8>(PageTableP8, data, bp, bw, x, y, values, count); return true;
        case P4: WriteRowT<P4>(PageTableP4, data, bp, bw, x, y, values, count); return true;
        case P8H: WriteRowT<P8H>(PageTableC32, data, bp, bw, x, y, values, count); return true;
        case P4HL: WriteRowT<P4HL>(PageTableC32, data, bp, bw, x, y, values, count); return true;
        case P4HH: WriteRowT<P4HH>(PageTableC32, data, bp, bw, x, y, values, count); return true;
        default: return false;
        }
    }

    void WriteNull(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
    }

    // Inverse of the 4-bit in-block layout: destination nibble (0..511) ->
    // source pixel (x, y) inside the 32x16 tile. ColumnTable4 maps (y, x) to
    // the nibble, so this is that table inverted (a fixed permutation, one
    // entry per nibble).
    struct T4TileSource
    {
        u8 x, y;
    };

    constexpr std::array<T4TileSource, 512> BuildT4Inverse()
    {
        std::array<T4TileSource, 512> inverse{};
        for (u32 y = 0; y < 16u; ++y)
            for (u32 x = 0; x < 32u; ++x)
                inverse[ColumnTable4[y][x]] = T4TileSource{static_cast<u8>(x), static_cast<u8>(y)};
        return inverse;
    }

    constexpr std::array<T4TileSource, 512> T4Inverse = BuildT4Inverse();

    // The destination byte's two nibbles come from fixed places in the source
    // (the GS column interleave), so the source offset and shift of each can be
    // precomputed once per upload - srcRowBytes is constant within one. The inner
    // loop runs 512 times per 256-byte block and a busy capture mirrors hundreds
    // of megabytes, so removing two multiplies and the (x, y) indirection from it
    // is worth the 1 KB of tables.
    T4TileTables BuildT4TileTables(u32 srcRowBytes)
    {
        T4TileTables t{};
        for (u32 byte = 0; byte < 256u; ++byte)
        {
            const T4TileSource lo = T4Inverse[2u * byte], hi = T4Inverse[2u * byte + 1u];
            t.loOffset[byte] = lo.y * srcRowBytes + (lo.x >> 1);
            t.hiOffset[byte] = hi.y * srcRowBytes + (hi.x >> 1);
            t.loShift[byte] = static_cast<u8>((lo.x & 1u) * 4u);
            t.hiShift[byte] = static_cast<u8>((hi.x & 1u) * 4u);
        }
        return t;
    }

    void WriteT4Tile(u8* data, u32 bp, u32 bw, u32 tileX, u32 tileY, const u8* src, const T4TileTables& t)
    {
        u8 block[256];
        for (u32 byte = 0; byte < 256u; ++byte)
        {
            const u8 v0 = static_cast<u8>((src[t.loOffset[byte]] >> t.loShift[byte]) & 0xFu);
            const u8 v1 = static_cast<u8>((src[t.hiOffset[byte]] >> t.hiShift[byte]) & 0xFu);
            block[byte] = static_cast<u8>(v0 | (v1 << 4));
        }
        const u32 blockBase = PixelByteAddress(static_cast<u32>(P4), bp, bw, tileX, tileY) & ~255u;
        std::memcpy(&data[blockBase & (MEMORY_SIZE - 1u)], block, 256u);
    }

    namespace
    {
        // One whole T4 block (32x16 pixels) with SSE, ~11 times faster than the
        // tables above. A column is four rows of 16 bytes stored as one 64-byte
        // run. Its bytes pair a pixel of row 0 (low nibble) with the pixel four
        // to the right in row 2, and likewise rows 1 and 3; in every second
        // column it is the upper row's pixels that are the shifted ones. Four
        // such bytes with even pixels (x, x + 8, x + 16, x + 24), four with odd.
        void WriteBlock4Sse(u8* dst, const u8* src, u32 srcRowBytes)
        {
            const __m128i low = _mm_set1_epi8(0x0F);
            const __m128i everyFourth = _mm_setr_epi8(0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15);
            const auto shifted = [](__m128i row)
            { return _mm_shufflehi_epi16(_mm_shufflelo_epi16(row, _MM_SHUFFLE(2, 3, 0, 1)), _MM_SHUFFLE(2, 3, 0, 1)); };
            const auto even = [&](__m128i a, __m128i b)
            {
                return _mm_shuffle_epi8(
                    _mm_or_si128(_mm_and_si128(a, low), _mm_slli_epi16(_mm_and_si128(b, low), 4)), everyFourth);
            };
            const auto odd = [&](__m128i a, __m128i b)
            {
                return _mm_shuffle_epi8(
                    _mm_or_si128(_mm_and_si128(_mm_srli_epi16(a, 4), low), _mm_andnot_si128(low, b)), everyFourth);
            };
            for (u32 column = 0; column < 4u; ++column, src += 4u * srcRowBytes, dst += 64)
            {
                __m128i r0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
                __m128i r1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + srcRowBytes));
                __m128i r2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 2u * srcRowBytes));
                __m128i r3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 3u * srcRowBytes));
                if ((column & 1u) == 0u)
                {
                    r2 = shifted(r2);
                    r3 = shifted(r3);
                }
                else
                {
                    r0 = shifted(r0);
                    r1 = shifted(r1);
                }
                const __m128i even02 = even(r0, r2), odd02 = odd(r0, r2), even13 = even(r1, r3), odd13 = odd(r1, r3);
                const __m128i a = _mm_unpacklo_epi32(even02, odd02), b = _mm_unpacklo_epi32(even13, odd13);
                const __m128i c = _mm_unpackhi_epi32(even02, odd02), d = _mm_unpackhi_epi32(even13, odd13);
                __m128i* out = reinterpret_cast<__m128i*>(dst);
                _mm_storeu_si128(out + 0, _mm_unpacklo_epi64(a, b));
                _mm_storeu_si128(out + 1, _mm_unpackhi_epi64(a, b));
                _mm_storeu_si128(out + 2, _mm_unpacklo_epi64(c, d));
                _mm_storeu_si128(out + 3, _mm_unpackhi_epi64(c, d));
            }
        }

        // Checked once against the tables, with every byte value in every place.
        bool Block4WriterMatchesTables()
        {
            constexpr u32 kRowBytes = 48u;
            std::vector<u8> src(kRowBytes * 16u), viaTables(MEMORY_SIZE), viaWriter(256u);
            const T4TileTables tables = BuildT4TileTables(kRowBytes);
            const u32 base = PixelByteAddress(static_cast<u32>(P4), 0u, 2u, 0u, 0u) & ~255u;
            for (u32 round = 0; round < 256u; ++round)
            {
                for (u32 i = 0; i < src.size(); ++i)
                    src[i] = static_cast<u8>(i * 73u + (i >> 5) * 29u + round);
                WriteT4Tile(viaTables.data(), 0u, 2u, 0u, 0u, src.data(), tables);
                WriteBlock4Sse(viaWriter.data(), src.data(), kRowBytes);
                if (std::memcmp(viaTables.data() + base, viaWriter.data(), 256u) != 0)
                    return false;
            }
            return true;
        }
    }

    void WriteT4Tiles(u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 w, u32 h, const u8* src)
    {
        static const bool sse = Block4WriterMatchesTables();
        const u32 rowBytes = w / 2u;
        if (!sse)
        {
            const T4TileTables tables = BuildT4TileTables(rowBytes);
            for (u32 tileY = 0; tileY < h; tileY += 16u)
                for (u32 tileX = 0; tileX < w; tileX += 32u)
                    WriteT4Tile(data, bp, bw, x + tileX, y + tileY, src + tileY * rowBytes + tileX / 2u, tables);
            return;
        }
        for (u32 tileY = 0; tileY < h; tileY += 16u)
            for (u32 tileX = 0; tileX < w; tileX += 32u)
            {
                const u32 base = PixelByteAddress(static_cast<u32>(P4), bp, bw, x + tileX, y + tileY) & ~255u;
                WriteBlock4Sse(&data[base & (MEMORY_SIZE - 1u)], src + tileY * rowBytes + tileX / 2u, rowBytes);
            }
    }

    namespace
    {
        // In-block byte offset of each pixel of a block, row-major (bw x bh).
        struct BlockLayout
        {
            u32 bw = 0, bh = 0, bytesPerPixel = 0;
            u8 offset[256] = {};
        };

        BlockLayout BuildBlockLayout(PixelStorageMode psm, u32 bw, u32 bh, u32 bytesPerPixel)
        {
            BlockLayout layout{bw, bh, bytesPerPixel, {}};
            for (u32 y = 0; y < bh; ++y)
                for (u32 x = 0; x < bw; ++x)
                    layout.offset[y * bw + x] = static_cast<u8>(PixelByteAddress(static_cast<u32>(psm), 0u, 1u, x, y) & 255u);
            return layout;
        }

        template <u32 BytesPerPixel>
        void WriteBlocksT(const BlockLayout& layout, u32 psm, u8* data, u32 bp, u32 bw, u32 x0, u32 y0, u32 w, u32 h,
                          const u8* src, u32 srcRowBytes)
        {
            u8 block[256];
            for (u32 by = 0; by < h; by += layout.bh)
                for (u32 bx = 0; bx < w; bx += layout.bw)
                {
                    const u8* blockSrc = src + by * srcRowBytes + bx * BytesPerPixel;
                    u32 i = 0;
                    for (u32 y = 0; y < layout.bh; ++y)
                    {
                        const u8* row = blockSrc + y * srcRowBytes;
                        for (u32 x = 0; x < layout.bw; ++x, ++i)
                            std::memcpy(block + layout.offset[i], row + x * BytesPerPixel, BytesPerPixel);
                    }
                    const u32 base = PixelByteAddress(psm, bp, bw, x0 + bx, y0 + by) & ~255u;
                    std::memcpy(&data[base & (MEMORY_SIZE - 1u)], block, 256u);
                }
        }
    }

    namespace
    {
        // One whole block of a 16- or 32-bit format with SSE. Inside a block a
        // column is two rows of pixels stored as one 64-byte run:
        //   CT16 (16x2 per column): words x0 x8 x1 x9 of row 0, the same of row 1,
        //        then x2 x10 x3 x11 of each row, ... - unpack_epi16 of each row's
        //        two halves, then unpack_epi64 across the rows;
        //   CT32 (8x2 per column): pixels 0-1 of row 0, 0-1 of row 1, 2-3 of row 0,
        //        ... - unpack_epi64 across the rows.
        // Checked once against the table-driven layout (blockWritersMatchLayout)
        // before use; the table loop stays the fallback.
        void WriteBlock16Sse(u8* dst, const u8* src, u32 srcRowBytes)
        {
            for (u32 column = 0; column < 4u; ++column)
            {
                const u8* r0 = src + (column * 2u) * srcRowBytes;
                const u8* r1 = r0 + srcRowBytes;
                const __m128i a0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r0));
                const __m128i b0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r0 + 16));
                const __m128i a1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r1));
                const __m128i b1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r1 + 16));
                const __m128i lo0 = _mm_unpacklo_epi16(a0, b0), lo1 = _mm_unpacklo_epi16(a1, b1);
                const __m128i hi0 = _mm_unpackhi_epi16(a0, b0), hi1 = _mm_unpackhi_epi16(a1, b1);
                __m128i* out = reinterpret_cast<__m128i*>(dst + column * 64u);
                _mm_storeu_si128(out + 0, _mm_unpacklo_epi64(lo0, lo1));
                _mm_storeu_si128(out + 1, _mm_unpackhi_epi64(lo0, lo1));
                _mm_storeu_si128(out + 2, _mm_unpacklo_epi64(hi0, hi1));
                _mm_storeu_si128(out + 3, _mm_unpackhi_epi64(hi0, hi1));
            }
        }

        void WriteBlock32Sse(u8* dst, const u8* src, u32 srcRowBytes)
        {
            for (u32 column = 0; column < 4u; ++column)
            {
                const u8* r0 = src + (column * 2u) * srcRowBytes;
                const u8* r1 = r0 + srcRowBytes;
                const __m128i a0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r0));
                const __m128i b0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r0 + 16));
                const __m128i a1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r1));
                const __m128i b1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r1 + 16));
                __m128i* out = reinterpret_cast<__m128i*>(dst + column * 64u);
                _mm_storeu_si128(out + 0, _mm_unpacklo_epi64(a0, a1));
                _mm_storeu_si128(out + 1, _mm_unpackhi_epi64(a0, a1));
                _mm_storeu_si128(out + 2, _mm_unpacklo_epi64(b0, b1));
                _mm_storeu_si128(out + 3, _mm_unpackhi_epi64(b0, b1));
            }
        }

        // The SSE writer must put every pixel where the layout table does.
        bool BlockWriterMatchesLayout(const BlockLayout& layout, void (*writer)(u8*, const u8*, u32))
        {
            const u32 rowBytes = layout.bw * layout.bytesPerPixel;
            u8 src[256], viaTable[256], viaWriter[256];
            for (u32 i = 0; i < 256u; ++i)
                src[i] = static_cast<u8>(i * 7u + 3u);
            for (u32 i = 0; i < layout.bw * layout.bh; ++i)
                std::memcpy(viaTable + layout.offset[i], src + i * layout.bytesPerPixel, layout.bytesPerPixel);
            writer(viaWriter, src, rowBytes);
            return std::memcmp(viaTable, viaWriter, 256u) == 0;
        }

        template <u32 BytesPerPixel>
        void WriteBlocksSse(void (*writer)(u8*, const u8*, u32), const BlockLayout& layout, u32 psm, u8* data, u32 bp,
                            u32 bw, u32 x0, u32 y0, u32 w, u32 h, const u8* src, u32 srcRowBytes)
        {
            for (u32 by = 0; by < h; by += layout.bh)
                for (u32 bx = 0; bx < w; bx += layout.bw)
                {
                    const u32 base = PixelByteAddress(psm, bp, bw, x0 + bx, y0 + by) & ~255u;
                    writer(&data[base & (MEMORY_SIZE - 1u)], src + by * srcRowBytes + bx * BytesPerPixel, srcRowBytes);
                }
        }
    }

    namespace
    {
        const BlockLayout* BlockLayoutFor(u32 psm)
        {
            static const BlockLayout c32 = BuildBlockLayout(C32, 8u, 8u, 4u);
            static const BlockLayout c16 = BuildBlockLayout(C16, 16u, 8u, 2u);
            static const BlockLayout c16s = BuildBlockLayout(C16S, 16u, 8u, 2u);
            static const BlockLayout p8 = BuildBlockLayout(P8, 16u, 16u, 1u);
            switch (static_cast<PixelStorageMode>(psm & 0x3Fu))
            {
            case C32: return &c32;
            case C16: return &c16;
            case C16S: return &c16s;
            case P8: return &p8;
            default: return nullptr;
            }
        }

        // Any rectangle, block by block: the block's base address once, then each
        // pixel at its fixed in-block offset (partial blocks keep the bytes the
        // rectangle does not cover).
        template <u32 BytesPerPixel>
        void WriteRectT(const BlockLayout& layout, u32 psm, u8* data, u32 bp, u32 bw, u32 x0, u32 y0, u32 w, u32 h,
                        const u8* src)
        {
            const u32 rowBytes = w * BytesPerPixel;
            const u32 x1 = x0 + w, y1 = y0 + h;
            for (u32 by = y0 - y0 % layout.bh; by < y1; by += layout.bh)
            {
                const u32 ys = std::max(by, y0), ye = std::min(by + layout.bh, y1);
                for (u32 bx = x0 - x0 % layout.bw; bx < x1; bx += layout.bw)
                {
                    const u32 xs = std::max(bx, x0), xe = std::min(bx + layout.bw, x1);
                    u8* block = &data[(PixelByteAddress(psm, bp, bw, bx, by) & ~255u) & (MEMORY_SIZE - 1u)];
                    for (u32 y = ys; y < ye; ++y)
                    {
                        const u8* row = src + (y - y0) * rowBytes + (xs - x0) * BytesPerPixel;
                        const u8* offset = layout.offset + (y - by) * layout.bw - bx;
                        for (u32 x = xs; x < xe; ++x, row += BytesPerPixel)
                            std::memcpy(block + offset[x], row, BytesPerPixel);
                    }
                }
            }
        }

        // 4-bit: the source is a row-major nibble stream (pixel n in byte n / 2,
        // low nibble first); ColumnTable4 gives each pixel's nibble in its block.
        void WriteRectP4(u8* data, u32 bp, u32 bw, u32 x0, u32 y0, u32 w, u32 h, const u8* src)
        {
            const u32 x1 = x0 + w, y1 = y0 + h;
            for (u32 by = y0 & ~15u; by < y1; by += 16u)
            {
                const u32 ys = std::max(by, y0), ye = std::min(by + 16u, y1);
                for (u32 bx = x0 & ~31u; bx < x1; bx += 32u)
                {
                    const u32 xs = std::max(bx, x0), xe = std::min(bx + 32u, x1);
                    u8* block = &data[(PixelByteAddress(static_cast<u32>(P4), bp, bw, bx, by) & ~255u) & (MEMORY_SIZE - 1u)];
                    for (u32 y = ys; y < ye; ++y)
                    {
                        u32 n = (y - y0) * w + (xs - x0);
                        const auto& columns = ColumnTable4[y - by];
                        for (u32 x = xs; x < xe; ++x, ++n)
                        {
                            const u32 value = (src[n >> 1] >> ((n & 1u) << 2)) & 0xFu;
                            const u32 nibble = columns[x - bx];
                            u8& byte = block[nibble >> 1];
                            const u32 shift = (nibble & 1u) << 2;
                            byte = static_cast<u8>((byte & ~(0xFu << shift)) | (value << shift));
                        }
                    }
                }
            }
        }

        void WriteRectAny(u32 psm, u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 w, u32 h, const u8* src)
        {
            if ((psm & 0x3Fu) == static_cast<u32>(P4))
                return WriteRectP4(data, bp, bw, x, y, w, h, src);
            const BlockLayout& layout = *BlockLayoutFor(psm);
            switch (layout.bytesPerPixel)
            {
            case 4u: WriteRectT<4u>(layout, psm, data, bp, bw, x, y, w, h, src); break;
            case 2u: WriteRectT<2u>(layout, psm, data, bp, bw, x, y, w, h, src); break;
            default: WriteRectT<1u>(layout, psm, data, bp, bw, x, y, w, h, src); break;
            }
        }

        // The rectangle writer must match the per-pixel writer (WriteRow) for
        // every format it takes, partial blocks and odd 4-bit row lengths
        // included. Checked once on two scratch copies of local memory.
        bool RectWriterMatchesPixelWriter()
        {
            std::vector<u8> viaRect(MEMORY_SIZE), viaPixels(MEMORY_SIZE);
            for (size_t i = 0; i < viaRect.size(); ++i)
                viaRect[i] = viaPixels[i] = static_cast<u8>(i * 131u + 7u);
            struct Case { PixelStorageMode format; u32 bp, bw, x, y, w, h; };
            const Case cases[] = {{C32, 64u, 1u, 0u, 0u, 8u, 2u},    {C32, 96u, 2u, 3u, 5u, 13u, 11u},
                                  {C16, 128u, 1u, 0u, 0u, 16u, 16u}, {C16S, 160u, 4u, 7u, 9u, 21u, 5u},
                                  {P8, 192u, 1u, 0u, 0u, 8u, 8u},    {P8, 224u, 2u, 5u, 3u, 27u, 19u},
                                  {P4, 256u, 1u, 0u, 0u, 16u, 16u},  {P4, 288u, 1u, 0u, 0u, 8u, 8u},
                                  {P4, 320u, 2u, 11u, 6u, 37u, 21u}, {P4, 352u, 4u, 64u, 32u, 9u, 3u}};
            for (const Case& c : cases)
            {
                const u32 psm = static_cast<u32>(c.format);
                const u32 bits = psm == static_cast<u32>(P4) ? 4u : BlockLayoutFor(psm)->bytesPerPixel * 8u;
                std::vector<u8> src((c.w * c.h * bits + 7u) / 8u);
                for (size_t i = 0; i < src.size(); ++i)
                    src[i] = static_cast<u8>(i * 37u + psm);
                WriteRectAny(psm, viaRect.data(), c.bp, c.bw, c.x, c.y, c.w, c.h, src.data());
                std::vector<u32> row(c.w);
                for (u32 y = 0; y < c.h; ++y)
                {
                    for (u32 x = 0; x < c.w; ++x)
                    {
                        const u32 n = y * c.w + x;
                        u32 value = 0u;
                        if (bits == 4u)
                            value = (src[n >> 1] >> ((n & 1u) << 2)) & 0xFu;
                        else
                            std::memcpy(&value, src.data() + n * (bits / 8u), bits / 8u);
                        row[x] = value;
                    }
                    WriteRow(psm, viaPixels.data(), c.bp, c.bw, c.x, c.y + y, row.data(), c.w);
                }
            }
            return viaRect == viaPixels;
        }
    }

    bool WriteRect(u32 psm, u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 w, u32 h, const u8* src)
    {
        const u32 format = psm & 0x3Fu;
        if (format != static_cast<u32>(P4) && !BlockLayoutFor(format))
            return false;
        if (w == 0u || h == 0u || x + w > 2048u || y + h > 2048u)
            return false;
        static const bool matches = []()
        {
            const bool ok = RectWriterMatchesPixelWriter();
            if (!ok)
                std::fprintf(stderr, "[gs] rectangle writer differs from the per-pixel writer; not used\n");
            return ok;
        }();
        if (!matches)
            return false;
        WriteRectAny(format, data, bp, bw, x, y, w, h, src);
        return true;
    }

    bool WriteBlocks(u32 psm, u8* data, u32 bp, u32 bw, u32 x, u32 y, u32 w, u32 h, const u8* src, u32 srcRowBytes)
    {
        const BlockLayout* layout = BlockLayoutFor(psm);
        if (!layout)
            return false;
        const BlockLayout& c16 = *BlockLayoutFor(static_cast<u32>(C16));
        const BlockLayout& c16s = *BlockLayoutFor(static_cast<u32>(C16S));
        const BlockLayout& c32 = *BlockLayoutFor(static_cast<u32>(C32));
        if (w == 0u || h == 0u || (x % layout->bw) != 0u || (y % layout->bh) != 0u || (w % layout->bw) != 0u ||
            (h % layout->bh) != 0u)
            return false;
        static const bool sse16 = BlockWriterMatchesLayout(c16, WriteBlock16Sse) && BlockWriterMatchesLayout(c16s, WriteBlock16Sse);
        static const bool sse32 = BlockWriterMatchesLayout(c32, WriteBlock32Sse);
        if (layout->bytesPerPixel == 2u && sse16)
        {
            WriteBlocksSse<2u>(WriteBlock16Sse, *layout, psm, data, bp, bw, x, y, w, h, src, srcRowBytes);
            return true;
        }
        if (layout->bytesPerPixel == 4u && sse32)
        {
            WriteBlocksSse<4u>(WriteBlock32Sse, *layout, psm, data, bp, bw, x, y, w, h, src, srcRowBytes);
            return true;
        }
        switch (layout->bytesPerPixel)
        {
        case 4u: WriteBlocksT<4u>(*layout, psm, data, bp, bw, x, y, w, h, src, srcRowBytes); break;
        case 2u: WriteBlocksT<2u>(*layout, psm, data, bp, bw, x, y, w, h, src, srcRowBytes); break;
        default: WriteBlocksT<1u>(*layout, psm, data, bp, bw, x, y, w, h, src, srcRowBytes); break;
        }
        return true;
    }

    // Kept for callers that mirror a single tile.
    void WriteT4Tile(u8* data, u32 bp, u32 bw, u32 tileX, u32 tileY, const u8* src, u32 srcRowBytes)
    {
        WriteT4Tile(data, bp, bw, tileX, tileY, src, BuildT4TileTables(srcRowBytes));
    }

    u32 ReadCT32(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<C32>::Read(PageTableC32, data, bp, bw, x, y);
    }

    u32 ReadZ32(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<Z32>::Read(PageTableZ32, data, bp, bw, x, y);
    }

    u32 ReadCT24(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<C24>::Read(PageTableC32, data, bp, bw, x, y);
    }

    u32 ReadZ24(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<Z24>::Read(PageTableZ32, data, bp, bw, x, y);
    }

    u32 ReadCT16(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<C16>::Read(PageTableC16, data, bp, bw, x, y);
    }

    u32 ReadCT16S(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<C16S>::Read(PageTableC16S, data, bp, bw, x, y);
    }

    u32 ReadZ16(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<Z16>::Read(PageTableZ16, data, bp, bw, x, y);
    }

    u32 ReadZ16S(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<Z16S>::Read(PageTableZ16S, data, bp, bw, x, y);
    }

    u32 ReadP8(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<P8>::Read(PageTableP8, data, bp, bw, x, y);
    }

    u32 ReadP8H(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<P8H>::Read(PageTableC32, data, bp, bw, x, y);
    }

    u32 ReadP4(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<P4>::Read(PageTableP4, data, bp, bw, x, y);
    }

    u32 ReadP4HL(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<P4HL>::Read(PageTableC32, data, bp, bw, x, y);
    }

    u32 ReadP4HH(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return PixelStorageTraits<P4HH>::Read(PageTableC32, data, bp, bw, x, y);
    }

    u32 ReadNull(u8* data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return 0;
    }
}


