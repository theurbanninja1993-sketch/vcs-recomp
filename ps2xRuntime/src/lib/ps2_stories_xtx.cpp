#include "runtime/ps2_stories_xtx.h"

#include "runtime/gs/gs_texture_replacements.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

// The format, as read from VCS (SLUS_215.90) and checked against the game's
// own copy in RAM (the radio logos decode byte-identically either way):
//
// - PS2/GAME.DTZ is one zlib stream. Its contents hold further zlib streams;
//   one of them unpacks to the frontend texture dictionary ("frontend1",
//   621516 bytes in VCS), another to the fonts.
// - A dictionary resource starts "xet\0" and is loaded as-is with its
//   pointers relocated; in the file they are offsets from its start. The
//   dictionary object sits at +0x20.
// - A texture record: +0x0 raster, +0x4 dictionary (0x20 in the file),
//   +0x8/+0xC list links, +0x10 name (NUL-terminated).
// - A raster: +0x8 pixels, +0xC flags: log2 width bits 0-5, log2 height bits
//   6-11, depth bits 12-15 (4 or 8). The pixels are rows of palette indices
//   (4-bit: low nibble first), the palette (RGBA, alpha 0..0x80) right after
//   them: 16 entries for 4-bit, 256 in the GS's CSM1 order for 8-bit.
// - LCS (SLUS_214.23) differs in the raster: pixels at +0x0, flags at +0x4,
//   and the indices are stored as the game uploads them: a w/2 x h/2 PSMCT32
//   image (8-bit) or PSMCT16 image (4-bit) that the GS then reads back as
//   PSMT8 / PSMT4. Decoding replays that through a model of GS memory; all
//   ten LCS radio logos come out right this way.
namespace
{
    // A small, bounds-checked inflater (RFC 1951). The nested streams are
    // found by scanning for zlib headers, so most candidates are not deflate
    // data at all: every read and write is checked and a bad stream is just
    // rejected (raylib's DecompressData crashed on one).
    class Inflater
    {
      public:
        Inflater(const uint8_t *in, size_t size, size_t limit) : m_in(in), m_size(size), m_limit(limit) {}

        bool run(std::vector<uint8_t> &out)
        {
            m_out = &out;
            for (;;)
            {
                const int last = bits(1), type = bits(2);
                if (m_bad)
                    return false;
                bool ok;
                if (type == 0)
                    ok = stored();
                else if (type == 1)
                    ok = fixedBlock();
                else if (type == 2)
                    ok = dynamicBlock();
                else
                    return false;
                if (!ok || m_bad)
                    return false;
                if (last)
                    return true;
            }
        }

      private:
        struct Huffman
        {
            uint16_t count[16]{};
            uint16_t symbol[320]{};
        };

        int bits(int need)
        {
            uint32_t value = m_bitBuf;
            while (m_bitCount < need)
            {
                if (m_pos >= m_size)
                {
                    m_bad = true;
                    return 0;
                }
                value |= static_cast<uint32_t>(m_in[m_pos++]) << m_bitCount;
                m_bitCount += 8;
            }
            m_bitBuf = value >> need;
            m_bitCount -= need;
            return static_cast<int>(value & ((1u << need) - 1u));
        }

        bool put(uint8_t byte)
        {
            if (m_out->size() >= m_limit)
                return false;
            m_out->push_back(byte);
            return true;
        }

        bool stored()
        {
            m_bitBuf = 0;
            m_bitCount = 0;
            if (m_pos + 4 > m_size)
                return false;
            const unsigned len = m_in[m_pos] | (m_in[m_pos + 1] << 8);
            const unsigned nlen = m_in[m_pos + 2] | (m_in[m_pos + 3] << 8);
            m_pos += 4;
            if (len != (~nlen & 0xFFFFu) || m_pos + len > m_size)
                return false;
            for (unsigned i = 0; i < len; ++i)
                if (!put(m_in[m_pos++]))
                    return false;
            return true;
        }

        int decode(const Huffman &h)
        {
            int code = 0, first = 0, index = 0;
            for (int len = 1; len < 16; ++len)
            {
                code |= bits(1);
                if (m_bad)
                    return -1;
                const int count = h.count[len];
                if (code - count < first)
                    return h.symbol[index + (code - first)];
                index += count;
                first += count;
                first <<= 1;
                code <<= 1;
            }
            return -1;
        }

        static bool build(Huffman &h, const uint16_t *lengths, int n)
        {
            std::memset(h.count, 0, sizeof(h.count));
            for (int i = 0; i < n; ++i)
                h.count[lengths[i]]++;
            if (h.count[0] == n)
                return true; // no codes: only valid if never used
            int left = 1;
            for (int len = 1; len < 16; ++len)
            {
                left <<= 1;
                left -= h.count[len];
                if (left < 0)
                    return false; // over-subscribed
            }
            uint16_t offs[16];
            offs[1] = 0;
            for (int len = 1; len < 15; ++len)
                offs[len + 1] = static_cast<uint16_t>(offs[len] + h.count[len]);
            for (int i = 0; i < n; ++i)
                if (lengths[i] != 0)
                    h.symbol[offs[lengths[i]]++] = static_cast<uint16_t>(i);
            return true;
        }

        bool codes(const Huffman &lencode, const Huffman &distcode)
        {
            static const uint16_t lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                               35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
            static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                             3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
            static const uint16_t dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                               193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
            static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                                             6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
            for (;;)
            {
                int symbol = decode(lencode);
                if (symbol < 0)
                    return false;
                if (symbol < 256)
                {
                    if (!put(static_cast<uint8_t>(symbol)))
                        return false;
                    continue;
                }
                if (symbol == 256)
                    return true;
                symbol -= 257;
                if (symbol >= 29)
                    return false;
                const size_t len = lbase[symbol] + static_cast<size_t>(bits(lext[symbol]));
                const int d = decode(distcode);
                if (d < 0 || d >= 30)
                    return false;
                const size_t dist = dbase[d] + static_cast<size_t>(bits(dext[d]));
                if (m_bad || dist > m_out->size())
                    return false;
                for (size_t i = 0; i < len; ++i)
                    if (!put((*m_out)[m_out->size() - dist]))
                        return false;
            }
        }

        bool fixedBlock()
        {
            Huffman lencode, distcode;
            uint16_t lengths[288];
            int i = 0;
            for (; i < 144; ++i)
                lengths[i] = 8;
            for (; i < 256; ++i)
                lengths[i] = 9;
            for (; i < 280; ++i)
                lengths[i] = 7;
            for (; i < 288; ++i)
                lengths[i] = 8;
            build(lencode, lengths, 288);
            for (i = 0; i < 30; ++i)
                lengths[i] = 5;
            build(distcode, lengths, 30);
            return codes(lencode, distcode);
        }

        bool dynamicBlock()
        {
            static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            const int nlen = bits(5) + 257, ndist = bits(5) + 1, ncode = bits(4) + 4;
            if (m_bad || nlen > 286 || ndist > 30)
                return false;
            uint16_t lengths[320] = {};
            for (int i = 0; i < ncode; ++i)
                lengths[order[i]] = static_cast<uint16_t>(bits(3));
            Huffman lencode, distcode;
            if (!build(lencode, lengths, 19))
                return false;
            int index = 0;
            while (index < nlen + ndist)
            {
                int symbol = decode(lencode);
                if (symbol < 0)
                    return false;
                if (symbol < 16)
                {
                    lengths[index++] = static_cast<uint16_t>(symbol);
                    continue;
                }
                uint16_t len = 0;
                int repeat;
                if (symbol == 16)
                {
                    if (index == 0)
                        return false;
                    len = lengths[index - 1];
                    repeat = 3 + bits(2);
                }
                else if (symbol == 17)
                    repeat = 3 + bits(3);
                else
                    repeat = 11 + bits(7);
                if (m_bad || index + repeat > nlen + ndist)
                    return false;
                while (repeat--)
                    lengths[index++] = len;
            }
            if (lengths[256] == 0)
                return false;
            if (!build(lencode, lengths, nlen) || !build(distcode, lengths + nlen, ndist))
                return false;
            return codes(lencode, distcode);
        }

        const uint8_t *m_in;
        size_t m_size, m_limit, m_pos = 0;
        uint32_t m_bitBuf = 0;
        int m_bitCount = 0;
        bool m_bad = false;
        std::vector<uint8_t> *m_out = nullptr;
    };

    // A zlib stream (2-byte header, deflate data; the checksum after it is
    // not needed), at most `limit` bytes of output.
    std::vector<uint8_t> inflateZlib(const uint8_t *data, size_t size, size_t limit = 64u << 20)
    {
        std::vector<uint8_t> out;
        if (size < 3 || (data[0] & 0x0F) != 8 || (data[1] & 0x20) != 0 || ((data[0] << 8) | data[1]) % 31 != 0)
            return out;
        Inflater inflater(data + 2, size - 2, limit);
        if (!inflater.run(out))
            out.clear();
        return out;
    }

    // GS local-memory swizzle tables (as in PCSX2's GS).
    constexpr uint8_t kBlock32[4][8] = {
        {0, 1, 4, 5, 16, 17, 20, 21},
        {2, 3, 6, 7, 18, 19, 22, 23},
        {8, 9, 12, 13, 24, 25, 28, 29},
        {10, 11, 14, 15, 26, 27, 30, 31},
    };
    constexpr uint8_t kColumn32[8][8] = {
        {0, 1, 4, 5, 8, 9, 12, 13},
        {2, 3, 6, 7, 10, 11, 14, 15},
        {16, 17, 20, 21, 24, 25, 28, 29},
        {18, 19, 22, 23, 26, 27, 30, 31},
        {32, 33, 36, 37, 40, 41, 44, 45},
        {34, 35, 38, 39, 42, 43, 46, 47},
        {48, 49, 52, 53, 56, 57, 60, 61},
        {50, 51, 54, 55, 58, 59, 62, 63},
    };
    constexpr uint8_t kBlock16[8][4] = {
        {0, 2, 8, 10},
        {1, 3, 9, 11},
        {4, 6, 12, 14},
        {5, 7, 13, 15},
        {16, 18, 24, 26},
        {17, 19, 25, 27},
        {20, 22, 28, 30},
        {21, 23, 29, 31},
    };
    constexpr uint8_t kColumn16[8][16] = {
        {0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27},
        {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31},
        {32, 34, 40, 42, 48, 50, 56, 58, 33, 35, 41, 43, 49, 51, 57, 59},
        {36, 38, 44, 46, 52, 54, 60, 62, 37, 39, 45, 47, 53, 55, 61, 63},
        {64, 66, 72, 74, 80, 82, 88, 90, 65, 67, 73, 75, 81, 83, 89, 91},
        {68, 70, 76, 78, 84, 86, 92, 94, 69, 71, 77, 79, 85, 87, 93, 95},
        {96, 98, 104, 106, 112, 114, 120, 122, 97, 99, 105, 107, 113, 115, 121, 123},
        {100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127},
    };
    constexpr uint8_t kBlock8[4][8] = {
        {0, 1, 4, 5, 16, 17, 20, 21},
        {2, 3, 6, 7, 18, 19, 22, 23},
        {8, 9, 12, 13, 24, 25, 28, 29},
        {10, 11, 14, 15, 26, 27, 30, 31},
    };
    constexpr uint8_t kColumn8[16][16] = {
        {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54},
        {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
        {33, 37, 1, 5, 49, 53, 17, 21, 35, 39, 3, 7, 51, 55, 19, 23},
        {41, 45, 9, 13, 57, 61, 25, 29, 43, 47, 11, 15, 59, 63, 27, 31},
        {96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86},
        {104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94},
        {65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119},
        {73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127},
        {128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182},
        {136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190},
        {161, 165, 129, 133, 177, 181, 145, 149, 163, 167, 131, 135, 179, 183, 147, 151},
        {169, 173, 137, 141, 185, 189, 153, 157, 171, 175, 139, 143, 187, 191, 155, 159},
        {224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214},
        {232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222},
        {193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247},
        {201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255},
    };
    constexpr uint8_t kBlock4[8][4] = {
        {0, 2, 8, 10},
        {1, 3, 9, 11},
        {4, 6, 12, 14},
        {5, 7, 13, 15},
        {16, 18, 24, 26},
        {17, 19, 25, 27},
        {20, 22, 28, 30},
        {21, 23, 29, 31},
    };
    constexpr uint16_t kColumn4[16][32] = {
        {0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106, 4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110},
        {16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122, 20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126},
        {65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43, 69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47},
        {81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59, 85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63},
        {192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170, 196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174},
        {208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186, 212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190},
        {129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235, 133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239},
        {145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251, 149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255},
        {256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362, 260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366},
        {272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378, 276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382},
        {321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299, 325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303},
        {337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315, 341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319},
        {448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426, 452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430},
        {464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442, 468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446},
        {385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491, 389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495},
        {401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507, 405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511},
    };

    constexpr uint32_t kGsBytes = 4u << 20;

    uint32_t gsAddr32(uint32_t x, uint32_t y, uint32_t bw)
    {
        const uint32_t page = (y / 32u) * bw + x / 64u;
        return (((page * 32u + kBlock32[(y % 32u) / 8u][(x % 64u) / 8u]) * 64u + kColumn32[y % 8u][x % 8u]) * 4u) % kGsBytes;
    }
    uint32_t gsAddr16(uint32_t x, uint32_t y, uint32_t bw)
    {
        const uint32_t page = (y / 64u) * bw + x / 64u;
        return (((page * 32u + kBlock16[(y % 64u) / 8u][(x % 64u) / 16u]) * 128u + kColumn16[y % 8u][x % 16u]) * 2u) % kGsBytes;
    }
    uint32_t gsAddr8(uint32_t x, uint32_t y, uint32_t bw)
    {
        const uint32_t page = (y / 64u) * (bw / 2u) + x / 128u;
        return ((page * 32u + kBlock8[(y % 64u) / 16u][(x % 128u) / 16u]) * 256u + kColumn8[y % 16u][x % 16u]) % kGsBytes;
    }
    uint32_t gsNibble4(uint32_t x, uint32_t y, uint32_t bw) // nibble address
    {
        const uint32_t page = (y / 128u) * (bw / 2u) + x / 128u;
        return ((page * 32u + kBlock4[(y % 128u) / 16u][(x % 128u) / 32u]) * 512u + kColumn4[y % 16u][x % 32u]) % (kGsBytes * 2u);
    }

    // LCS: the stored indices, uploaded as PSMCT32 (8-bit) or PSMCT16 (4-bit)
    // at half width and height, read back as PSMT8 / PSMT4 in plain rows.
    std::vector<uint8_t> unswizzleLcs(const uint8_t *src, uint32_t w, uint32_t h, uint32_t depth)
    {
        std::vector<uint8_t> gs(kGsBytes, 0);
        std::vector<uint8_t> indices(static_cast<size_t>(w) * h);
        const uint32_t uw = w / 2u, uh = h / 2u, uploadBw = std::max(1u, (uw + 63u) / 64u);
        const uint32_t readBw = std::max(2u, ((w + 63u) / 64u + 1u) & ~1u);
        if (depth == 8)
        {
            for (uint32_t y = 0; y < uh; ++y)
                for (uint32_t x = 0; x < uw; ++x)
                    std::memcpy(gs.data() + gsAddr32(x, y, uploadBw), src + (static_cast<size_t>(y) * uw + x) * 4u, 4u);
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                    indices[static_cast<size_t>(y) * w + x] = gs[gsAddr8(x, y, readBw)];
        }
        else
        {
            for (uint32_t y = 0; y < uh; ++y)
                for (uint32_t x = 0; x < uw; ++x)
                    std::memcpy(gs.data() + gsAddr16(x, y, uploadBw), src + (static_cast<size_t>(y) * uw + x) * 2u, 2u);
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                {
                    const uint32_t n = gsNibble4(x, y, readBw);
                    const uint8_t byte = gs[n >> 1];
                    indices[static_cast<size_t>(y) * w + x] = (n & 1u) ? (byte >> 4) : (byte & 0x0Fu);
                }
        }
        return indices;
    }

    uint32_t read32(const std::vector<uint8_t> &b, size_t at)
    {
        uint32_t v = 0;
        if (at + 4 <= b.size())
            std::memcpy(&v, b.data() + at, 4);
        return v;
    }

    bool decode(const std::vector<uint8_t> &x, size_t record, Ps2StoriesLayout layout, Ps2StoriesTexture &out)
    {
        const bool lcs = layout == Ps2StoriesLayout::Lcs;
        const uint32_t raster = read32(x, record);
        if (static_cast<size_t>(raster) + 16u > x.size())
            return false;
        const uint32_t pixels = read32(x, raster + (lcs ? 0u : 8u)), flags = read32(x, raster + (lcs ? 4u : 12u));
        const uint32_t lw = flags & 0x3Fu, lh = (flags >> 6) & 0x3Fu, depth = (flags >> 12) & 0xFu;
        if (lw > 10 || lh > 10 || (depth != 4 && depth != 8))
            return false;
        const uint32_t w = 1u << lw, h = 1u << lh, count = w * h;
        const uint32_t pixelBytes = depth == 8 ? count : count / 2;
        const uint32_t palette = pixels + pixelBytes, entries = depth == 8 ? 256u : 16u;
        if (static_cast<size_t>(palette) + entries * 4u > x.size())
            return false;
        // LCS logos are at least 2x2 so the half-size upload exists.
        std::vector<uint8_t> unswizzled;
        if (lcs)
        {
            if (w < 2u || h < 2u)
                return false;
            unswizzled = unswizzleLcs(x.data() + pixels, w, h, depth);
        }
        out.width = static_cast<int>(w);
        out.height = static_cast<int>(h);
        out.rgba.resize(static_cast<size_t>(count) * 4u);
        for (uint32_t k = 0; k < count; ++k)
        {
            uint32_t index;
            if (lcs)
            {
                const uint32_t i = unswizzled[k];
                index = depth == 8 ? ((i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1)) : i;
            }
            else if (depth == 8)
            {
                const uint32_t i = x[pixels + k];
                index = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1); // CSM1
            }
            else
            {
                const uint8_t byte = x[pixels + k / 2];
                index = (k & 1u) ? (byte >> 4) : (byte & 0x0Fu);
            }
            const uint8_t *c = x.data() + palette + index * 4u;
            uint8_t *o = out.rgba.data() + static_cast<size_t>(k) * 4u;
            o[0] = c[0];
            o[1] = c[1];
            o[2] = c[2];
            o[3] = static_cast<uint8_t>(std::min(255, c[3] * 2));
        }
        // The palette as the GS holds it, in index order (PCSX2's CLUT hash;
        // checked against the dumped names of all nine VCS radio logos).
        std::vector<uint8_t> clut(entries * 4u);
        for (uint32_t i = 0; i < entries; ++i)
        {
            const uint32_t e = depth == 8 ? ((i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1)) : i;
            std::memcpy(clut.data() + i * 4u, x.data() + palette + e * 4u, 4u);
        }
        out.clutHash = XXH3_64bits(clut.data(), clut.size());
        out.gsBits = gsrepl::makeBits(depth == 8 ? 0x13u : 0x14u, lw, lh, 0, 0, 0);
        return true;
    }

    // A record named `name` anywhere in `x` whose raster looks right (for
    // dictionaries kept uncompressed inside GAME.DTZ itself, where the
    // dictionary sits elsewhere than +0x20 and offsets are from the file's
    // start; VCS keeps the HUD's fist and remote-grenade icons there).
    size_t findRecordAnywhere(const std::vector<uint8_t> &x, const std::string &name)
    {
        const std::string key = name + std::string(1, '\0');
        for (auto it = x.begin(); (it = std::search(it, x.end(), key.begin(), key.end())) != x.end(); ++it)
        {
            const size_t at = static_cast<size_t>(it - x.begin());
            if (at < 0x10 || (at & 3u) != 0u)
                continue;
            const uint32_t raster = read32(x, at - 0x10), dict = read32(x, at - 0x0C);
            if (raster == 0u || raster + 16u > x.size() || dict == 0u || dict >= x.size())
                continue;
            const uint32_t flags = read32(x, raster + 12u);
            const uint32_t depth = (flags >> 12) & 0xFu;
            if ((flags & 0x3Fu) <= 10u && ((flags >> 6) & 0x3Fu) <= 10u && (depth == 4u || depth == 8u))
                return at - 0x10;
        }
        return 0;
    }

    // The texture record named `name` in dictionary `x` (its name field at a
    // word boundary, the dictionary pointer before it 0x20), or 0.
    size_t findRecord(const std::vector<uint8_t> &x, const std::string &name)
    {
        const std::string key = name + std::string(1, '\0');
        for (auto it = x.begin(); (it = std::search(it, x.end(), key.begin(), key.end())) != x.end(); ++it)
        {
            const size_t at = static_cast<size_t>(it - x.begin());
            if (at >= 0x10 && (at & 3u) == 0u && read32(x, at - 0x0C) == 0x20u)
                return at - 0x10;
        }
        return 0;
    }
}

std::vector<Ps2StoriesTexture> ps2StoriesReadTextures(const std::filesystem::path &gameDtz,
                                                      const std::vector<std::string> &names,
                                                      Ps2StoriesLayout layout)
{
    std::vector<Ps2StoriesTexture> found;
    if (names.empty())
        return found;
    std::ifstream file(gameDtz, std::ios::binary);
    if (!file)
        return found;
    const std::vector<uint8_t> packed((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::vector<uint8_t> game = inflateZlib(packed.data(), packed.size());
    if (game.empty())
        return found;
    // The nested streams: a zlib header whose contents start "xet" and hold
    // the first name's record.
    const std::string first = names.front() + std::string(1, '\0');
    for (size_t i = 0; i + 2 < game.size(); ++i)
    {
        if (game[i] != 0x78 || (game[i + 1] != 0x01 && game[i + 1] != 0x5E && game[i + 1] != 0x9C && game[i + 1] != 0xDA))
            continue;
        // Most candidates are not streams at all and fail within bytes.
        const std::vector<uint8_t> x = inflateZlib(game.data() + i, game.size() - i, 4u << 20);
        if (x.size() < 0x40 || std::memcmp(x.data(), "xet", 4) != 0)
            continue;
        if (std::search(x.begin(), x.end(), first.begin(), first.end()) == x.end())
            continue;
        for (const std::string &name : names)
        {
            Ps2StoriesTexture texture;
            texture.name = name;
            if (const size_t record = findRecord(x, name); record != 0 && decode(x, record, layout, texture))
                found.push_back(std::move(texture));
        }
        return found;
    }
    // Not in a compressed dictionary: an uncompressed one inside the file.
    for (const std::string &name : names)
    {
        Ps2StoriesTexture texture;
        texture.name = name;
        if (const size_t record = findRecordAnywhere(game, name); record != 0 && decode(game, record, layout, texture))
            found.push_back(std::move(texture));
    }
    return found;
}

std::vector<Ps2StoriesTexture> ps2StoriesReadArchiveTextures(const std::filesystem::path &archive,
                                                             const std::vector<std::string> &names,
                                                             Ps2StoriesLayout layout)
{
    std::vector<Ps2StoriesTexture> found;
    std::ifstream file(archive, std::ios::binary);
    if (!file || names.empty())
        return found;
    const std::vector<uint8_t> img((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    std::vector<bool> done(names.size(), false);
    size_t left = names.size();
    for (size_t sector = 0; sector + 0x40 <= img.size() && left > 0; sector += 2048)
    {
        if (std::memcmp(img.data() + sector, "xet", 4) != 0)
            continue;
        // The resource's size (header +0x8), within reason.
        uint32_t size = read32(img, sector + 8);
        if (size < 0x40 || size > (4u << 20) || sector + size > img.size())
            size = static_cast<uint32_t>(std::min<size_t>(img.size() - sector, 1u << 20));
        const std::vector<uint8_t> dict(img.begin() + static_cast<std::ptrdiff_t>(sector),
                                        img.begin() + static_cast<std::ptrdiff_t>(sector + size));
        for (size_t n = 0; n < names.size(); ++n)
        {
            if (done[n])
                continue;
            Ps2StoriesTexture texture;
            texture.name = names[n];
            if (const size_t record = findRecord(dict, names[n]); record != 0 && decode(dict, record, layout, texture))
            {
                found.push_back(std::move(texture));
                done[n] = true;
                --left;
            }
        }
    }
    return found;
}

std::vector<uint8_t> ps2StoriesInflate(const std::vector<uint8_t> &packed)
{
    return inflateZlib(packed.data(), packed.size());
}
