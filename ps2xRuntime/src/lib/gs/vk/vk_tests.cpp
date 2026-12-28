#include "runtime/gs/vk/vk_gs.h"

#if defined(PS2X_HAS_VULKAN)

#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>

// Self-tests of the Vulkan GS passes (PS2X_VK_PROBE=1). They drive GsGpu
// through the same recording path the backend uses, flushing where they read.

namespace gsvk
{
    namespace
    {
        constexpr size_t kVramBytes = GsGpu::kVramBytes;

        uint32_t streamBits(uint32_t psm)
        {
            return static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(psm)));
        }

        std::vector<uint8_t> g_base; // memoryTest's starting memory (debug counts)

        // The 2.3 test's view of GsGpu: every call flushes and reports.
        struct TestMemory
        {
            GsGpu gpu;
            explicit TestMemory(Context &vk) : gpu(vk) {}
            bool ok() const { return gpu.ok(); }
            const std::string &error() const { return gpu.error(); }
            bool writeAll(const uint8_t *data)
            {
                gpu.uploadVram(0, GsGpu::kVramBytes, data);
                return gpu.flush();
            }
            bool readAll(std::vector<uint8_t> &out)
            {
                out.resize(kVramBytes);
                return gpu.downloadVram(out.data());
            }
            bool readClut(uint32_t slot, std::vector<uint32_t> &out) { return gpu.downloadClut(slot, out); }
            bool hostToLocal(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw,
                             uint32_t first, uint32_t pixels, const uint8_t *data, size_t bytes)
            {
                gpu.hostToLocal(dbp, dbw, dpsm, dsax, dsay, rrw, first, pixels, data, bytes);
                return gpu.flush();
            }
            bool localToLocal(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t ssax, uint32_t ssay, uint32_t dbp,
                              uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw, uint32_t rrh,
                              uint32_t dir, bool overlap)
            {
                gpu.localToLocal(sbp, sbw, spsm, ssax, ssay, dbp, dbw, dpsm, dsax, dsay, rrw, rrh, dir, overlap);
                return gpu.flush();
            }
            bool clutLoad(uint32_t cpsm, uint32_t cbp, uint32_t csm, uint32_t csa, uint32_t cbw, uint32_t cou,
                          uint32_t cov, bool fourBit, uint32_t slot)
            {
                gpu.clutLoad(cpsm, cbp, csm, csa, cbw, cou, cov, fourBit, slot);
                return gpu.flush();
            }
        };

        // The 2.4 test's view: targets with their place in local memory.
        struct TestDraw
        {
            struct Target
            {
                GsGpu::Target *gpu;
                uint32_t block, bw, psm, width, height;
            };
            GsGpu &gpu;
            std::vector<std::unique_ptr<Target>> targets;
            explicit TestDraw(GsGpu &g) : gpu(g) {}
            bool ok() const { return gpu.ok(); }
            const std::string &error() const { return gpu.error(); }
            Target *makeTarget(bool depth, uint32_t block, uint32_t bw, uint32_t psm, uint32_t height)
            {
                GsGpu::Target *t = gpu.makeTarget(depth, bw * 64u, height);
                if (t == nullptr)
                    return nullptr;
                targets.push_back(std::make_unique<Target>(Target{t, block, bw, psm, bw * 64u, height}));
                return targets.back().get();
            }
            bool load(Target &t)
            {
                gpu.loadRows(*t.gpu, t.block, t.bw, t.psm, 0, t.height);
                return gpu.ok();
            }
            bool resolve(Target &t)
            {
                gpu.resolveRows(*t.gpu, t.block, t.bw, t.psm, 0, t.height);
                return gpu.ok();
            }
            bool draw(Target &color, Target *depth, const DrawSetup &setup, const std::vector<Vertex> &vertices)
            {
                gpu.draw(*color.gpu, depth ? depth->gpu : nullptr, setup, vertices.data(), vertices.size());
                return gpu.ok();
            }
        };
    }


    bool memoryTest(Context &vk)
    {
        TestMemory gpu(vk);
        if (!gpu.ok())
        {
            std::cerr << "[vk] memory: setup failed (" << gpu.error() << ")" << std::endl;
            return false;
        }
        std::vector<uint8_t> cpuVram(kVramBytes, 0u);
        GSCpuBackend cpu;
        cpu.Initialize(cpuVram.data(), static_cast<uint32_t>(kVramBytes));

        std::mt19937 rng(1234u);
        auto randomBytes = [&](size_t n)
        {
            std::vector<uint8_t> v(n);
            for (uint8_t &b : v)
                b = static_cast<uint8_t>(rng());
            return v;
        };

        uint32_t operations = 0;
        std::string firstFailure;
        auto compareVram = [&](const std::string &what) -> bool
        {
            std::vector<uint8_t> gpuVram;
            if (!gpu.readAll(gpuVram))
            {
                firstFailure = what + ": readback failed";
                return false;
            }
            if (std::getenv("PS2X_VK_MEMTEST_DEBUG"))
            {
                size_t diff = 0, gpuChanged = 0, cpuChanged = 0;
                for (size_t i = 0; i < kVramBytes; ++i)
                {
                    diff += gpuVram[i] != cpuVram[i];
                    gpuChanged += gpuVram[i] != g_base[i];
                    cpuChanged += cpuVram[i] != g_base[i];
                }
                std::cerr << "[vk] memtest " << what << ": differ " << diff << ", gpu changed " << gpuChanged
                          << ", cpu changed " << cpuChanged << std::endl;
            }
            for (size_t i = 0; i < kVramBytes; ++i)
                if (gpuVram[i] != cpuVram[i])
                {
                    char text[96];
                    std::snprintf(text, sizeof(text), ": byte 0x%zx is %02x, CPU %02x", i, gpuVram[i], cpuVram[i]);
                    firstFailure = what + text;
                    return false;
                }
            return true;
        };

        // 1. Host -> local in every pixel format, at odd positions and widths,
        //    over memory that already holds data (so partial-word formats
        //    must keep the neighbouring bits).
        {
            const std::vector<uint8_t> base = randomBytes(kVramBytes);
            g_base = base;
            std::memcpy(cpuVram.data(), base.data(), kVramBytes);
            if (!gpu.writeAll(base.data()))
            {
                std::cerr << "[vk] memory: initial write failed (" << gpu.error() << ")" << std::endl;
                return false;
            }
        }
        struct Upload
        {
            uint32_t psm, dbp, dbw, x, y, w, h;
        };
        const Upload uploads[] = {
            {0x00, 0, 10, 3, 5, 97, 33},      // CT32
            {0x01, 512, 4, 1, 2, 60, 17},     // CT24
            {0x02, 1024, 8, 7, 9, 130, 21},   // CT16
            {0x0A, 2048, 6, 0, 0, 64, 64},    // CT16S
            {0x13, 3000, 4, 5, 11, 129, 40},  // T8
            {0x14, 3500, 2, 13, 3, 255, 70},  // T4
            {0x1B, 4096, 4, 2, 2, 50, 30},    // T8H
            {0x24, 5000, 4, 1, 1, 66, 20},    // T4HL
            {0x2C, 5000, 4, 9, 4, 66, 20},    // T4HH (same buffer as T4HL)
            {0x30, 6000, 8, 4, 7, 100, 50},   // Z32
            {0x31, 7000, 4, 0, 3, 77, 13},    // Z24
            {0x32, 8000, 8, 6, 6, 120, 44},   // Z16
            {0x3A, 9000, 8, 3, 1, 90, 37},    // Z16S
        };
        bool same = true;
        for (const Upload &u : uploads)
        {
            const uint32_t pixels = u.w * u.h;
            const size_t bytes = (static_cast<size_t>(pixels) * streamBits(u.psm) + 7u) / 8u;
            const std::vector<uint8_t> stream = randomBytes((bytes + 15u) & ~size_t(15u));
            GSTransferCommand command;
            command.bitbltbuf.dbp = u.dbp;
            command.bitbltbuf.dbw = static_cast<uint8_t>(u.dbw);
            command.bitbltbuf.dpsm = static_cast<uint8_t>(u.psm);
            command.trxpos.dsax = static_cast<uint16_t>(u.x);
            command.trxpos.dsay = static_cast<uint16_t>(u.y);
            command.trxreg.rrw = static_cast<uint16_t>(u.w);
            command.trxreg.rrh = static_cast<uint16_t>(u.h);
            command.direction = 0; // host -> local
            cpu.BeginTransfer(command);
            cpu.UploadImage(stream.data(), static_cast<uint32_t>(bytes));
            // The GPU side in two pieces, as a stream split across GIF packets.
            // GIF packets carry whole 128-bit words: a split never cuts a
            // pixel. 32 pixels is a whole number of words in every format.
            const uint32_t half = (pixels / 2u) & ~31u;
            const size_t halfBytes = (static_cast<size_t>(half) * streamBits(u.psm)) / 8u;
            same = gpu.hostToLocal(u.dbp, u.dbw, u.psm, u.x, u.y, u.w, 0, half, stream.data(), halfBytes + 16u) &&
                   gpu.hostToLocal(u.dbp, u.dbw, u.psm, u.x, u.y, u.w, half, pixels - half,
                                   stream.data() + halfBytes, stream.size() - halfBytes);
            char what[48];
            std::snprintf(what, sizeof(what), "upload psm 0x%02x", u.psm);
            if (!same)
            {
                firstFailure = std::string(what) + ": " + gpu.error();
                break;
            }
            ++operations;
            if (!(same = compareVram(what)))
                break;
        }

        // 2. Local -> local: plain, mirrored (DIR), format-converting and
        //    overlapping copies.
        struct Copy
        {
            uint32_t spsm, sbp, sbw, sx, sy, dpsm, dbp, dbw, dx, dy, w, h, dir;
        };
        const Copy copies[] = {
            {0x00, 0, 10, 3, 5, 0x00, 10000, 10, 0, 0, 97, 33, 0},  // CT32 -> CT32
            {0x02, 1024, 8, 7, 9, 0x02, 11000, 8, 2, 2, 64, 21, 3}, // CT16, mirrored both ways
            {0x13, 3000, 4, 5, 11, 0x13, 12000, 4, 0, 1, 128, 40, 1},
            {0x14, 3500, 2, 13, 3, 0x14, 12500, 2, 3, 3, 200, 60, 2},
            {0x00, 0, 10, 0, 0, 0x00, 0, 10, 8, 4, 64, 32, 0},      // overlapping (same buffer)
        };
        for (const Copy &c : copies)
        {
            if (!same)
                break;
            // Overlap, as the GL renderer decides it: the same page ranges.
            const bool overlap = c.sbp == c.dbp;
            GSTransferCommand command;
            command.bitbltbuf.sbp = c.sbp;
            command.bitbltbuf.sbw = static_cast<uint8_t>(c.sbw);
            command.bitbltbuf.spsm = static_cast<uint8_t>(c.spsm);
            command.bitbltbuf.dbp = c.dbp;
            command.bitbltbuf.dbw = static_cast<uint8_t>(c.dbw);
            command.bitbltbuf.dpsm = static_cast<uint8_t>(c.dpsm);
            command.trxpos.ssax = static_cast<uint16_t>(c.sx);
            command.trxpos.ssay = static_cast<uint16_t>(c.sy);
            command.trxpos.dsax = static_cast<uint16_t>(c.dx);
            command.trxpos.dsay = static_cast<uint16_t>(c.dy);
            command.trxpos.dir = static_cast<uint8_t>(c.dir);
            command.trxreg.rrw = static_cast<uint16_t>(c.w);
            command.trxreg.rrh = static_cast<uint16_t>(c.h);
            command.direction = 2; // local -> local
            cpu.BeginTransfer(command);
            same = gpu.localToLocal(c.sbp, c.sbw, c.spsm, c.sx, c.sy, c.dbp, c.dbw, c.dpsm, c.dx, c.dy, c.w, c.h,
                                    c.dir, overlap);
            char what[64];
            std::snprintf(what, sizeof(what), "copy psm 0x%02x dir %u%s", c.spsm, c.dir, overlap ? " overlap" : "");
            if (!same)
            {
                firstFailure = std::string(what) + ": " + gpu.error();
                break;
            }
            ++operations;
            same = compareVram(what);
        }

        // 3. CLUT loads: 32- and 16-bit palettes, CSM1 and CSM2, 4- and 8-bit.
        struct ClutCase
        {
            uint32_t cpsm, cbp, csm, csa, psm, cbw, cou, cov;
        };
        const ClutCase cluts[] = {
            {0x00, 0, 0, 0, 0x13, 0, 0, 0},   // CT32, T8, CSM1
            {0x00, 0, 0, 3, 0x14, 0, 0, 0},   // CT32, T4, CSA 3
            {0x02, 1024, 0, 17, 0x14, 0, 0, 0}, // CT16, T4, CSA 17
            {0x02, 1024, 0, 0, 0x13, 0, 0, 0},  // CT16, T8
            {0x0A, 2048, 1, 0, 0x14, 4, 1, 3},  // CT16S, CSM2
        };
        uint32_t slot = 1;
        for (const ClutCase &c : cluts)
        {
            if (!same)
                break;
            GSTex0Reg tex0;
            tex0.psm = static_cast<uint8_t>(c.psm);
            tex0.cbp = c.cbp;
            tex0.cpsm = static_cast<uint8_t>(c.cpsm);
            tex0.csm = static_cast<uint8_t>(c.csm);
            tex0.csa = static_cast<uint8_t>(c.csa);
            tex0.cld = 1; // load now
            GSTexClutReg texclut;
            texclut.cbw = static_cast<uint8_t>(c.cbw);
            texclut.cou = static_cast<uint8_t>(c.cou);
            texclut.cov = static_cast<uint16_t>(c.cov);
            cpu.LoadClut(tex0, texclut);
            // The GPU pool starts each slot empty, the CPU table carries the
            // previous palette: load the previous case's palette first too.
            const bool fourBit = c.psm == 0x14u || c.psm == 0x24u || c.psm == 0x2Cu;
            same = gpu.clutLoad(c.cpsm, c.cbp, c.csm, c.csa, c.cbw, c.cou, c.cov, fourBit, slot);
            std::vector<uint32_t> table;
            same = same && gpu.readClut(slot, table);
            char what[64];
            std::snprintf(what, sizeof(what), "clut cpsm 0x%02x csm %u csa %u", c.cpsm, c.csm, c.csa);
            if (!same)
            {
                firstFailure = std::string(what) + ": " + gpu.error();
                break;
            }
            ++operations;
            // Compare the entries this load wrote (the rest of a GPU slot is
            // zero, the CPU table keeps older palettes there).
            const auto &cpuTable = cpu.clutTable();
            const bool sixteen = c.cpsm == 0x02u || c.cpsm == 0x0Au;
            const uint32_t count = fourBit ? 16u : 256u;
            const uint32_t base = (c.csa & (sixteen ? 0x1Fu : 0x0Fu)) << 4;
            for (uint32_t e = 0; e < count && same; ++e)
            {
                const uint32_t index = ((c.csm == 0u && !sixteen && !fourBit) ? e : base + e) & (sixteen ? 0x1FFu : 0xFFu);
                for (uint32_t half = 0; half < (sixteen ? 1u : 2u) && same; ++half)
                {
                    const uint32_t i = index + half * 256u;
                    if ((table[i] & 0xFFFFu) != cpuTable[i])
                    {
                        char text[64];
                        std::snprintf(text, sizeof(text), ": entry %u is %04x, CPU %04x", i, table[i], cpuTable[i]);
                        firstFailure = std::string(what) + text;
                        same = false;
                    }
                }
            }
            ++slot;
        }

        std::cerr << "[vk] memory: " << operations << " transfers and CLUT loads "
                  << (same ? "match the CPU renderer" : "DIFFER: " + firstFailure) << std::endl;
        return same;
    }


    namespace
    {
        GSVertex vtx(float x, float y, uint32_t z, uint32_t rgba, float s = 0.0f, float t = 0.0f, float q = 1.0f,
                     uint8_t fog = 0)
        {
            GSVertex v;
            v.x = x;
            v.y = y;
            v.z = z;
            v.r = rgba & 0xFFu;
            v.g = (rgba >> 8) & 0xFFu;
            v.b = (rgba >> 16) & 0xFFu;
            v.a = rgba >> 24;
            v.s = s;
            v.t = t;
            v.q = q;
            // Fixed-point texel coordinates for FST draws: s, t are texels.
            v.u = static_cast<uint16_t>(s * 16.0f);
            v.v = static_cast<uint16_t>(t * 16.0f);
            v.fog = fog;
            return v;
        }

        struct Case
        {
            const char *name;
            GSDrawState state;
            std::vector<std::vector<GSVertex>> prims;
        };
    }

    bool drawTest(Context &vk)
    {
        TestMemory memory(vk);
        if (!memory.ok())
        {
            std::cerr << "[vk] draw: memory setup failed (" << memory.error() << ")" << std::endl;
            return false;
        }
        TestDraw gpu(memory.gpu);
        if (!gpu.ok())
        {
            std::cerr << "[vk] draw: setup failed (" << gpu.error() << ")" << std::endl;
            return false;
        }

        // Layout: frame 256x128 CT32 at page 0, Z32 at page 16, a T8 texture
        // (128x64) at block 0x2000, a CT32 one (64x64) at 0x2800, a CT32
        // palette (16x16) at 0x3000.
        constexpr uint32_t kFbw = 4, kWidth = 256, kHeight = 128, kZbp = 16;
        constexpr uint32_t kT8 = 0x2000, kCt32Tex = 0x2800, kPalette = 0x3000;
        const size_t vramBytes = 4u << 20;
        std::vector<uint8_t> cpuVram(vramBytes, 0u);
        GSCpuBackend cpu;
        cpu.Initialize(cpuVram.data(), static_cast<uint32_t>(vramBytes));
        std::mt19937 rng(99u);
        {
            for (uint8_t &b : cpuVram)
                b = static_cast<uint8_t>(rng());
            // Depth starts at values a 32-bit float holds exactly (the GL
            // renderer's depth targets are float, like these).
            for (size_t i = kZbp * 32u * 256u; i < kZbp * 32u * 256u + kWidth * kHeight * 4u; i += 4)
            {
                const uint32_t z = (rng() & 0x3FFu) << 12;
                std::memcpy(&cpuVram[i], &z, 4);
            }
        }
        auto upload = [&](uint32_t dbp, uint32_t dbw, uint32_t psm, uint32_t w, uint32_t h,
                          const std::vector<uint8_t> &data)
        {
            GSTransferCommand command;
            command.bitbltbuf.dbp = dbp;
            command.bitbltbuf.dbw = static_cast<uint8_t>(dbw);
            command.bitbltbuf.dpsm = static_cast<uint8_t>(psm);
            command.trxreg.rrw = static_cast<uint16_t>(w);
            command.trxreg.rrh = static_cast<uint16_t>(h);
            command.direction = 0;
            cpu.BeginTransfer(command);
            cpu.UploadImage(data.data(), static_cast<uint32_t>(data.size()));
        };
        std::vector<uint8_t> t8(128 * 64), ct32Tex(64 * 64 * 4), palette(256 * 4);
        for (size_t i = 0; i < t8.size(); ++i)
            t8[i] = static_cast<uint8_t>((i % 128) / 8 + 16 * ((i / 128) / 8)); // 8x8 checks of indices
        for (size_t i = 0; i < ct32Tex.size(); ++i)
            ct32Tex[i] = static_cast<uint8_t>(rng());
        for (size_t i = 0; i < palette.size(); ++i)
            palette[i] = static_cast<uint8_t>(i % 4 == 3 ? (rng() & 0xFFu) : rng());
        upload(kT8, 2, 0x13, 128, 64, t8);
        upload(kCt32Tex, 1, 0x00, 64, 64, ct32Tex);
        upload(kPalette, 1, 0x00, 16, 16, palette);
        GSTex0Reg clutTex0;
        clutTex0.psm = 0x13;
        clutTex0.cbp = kPalette;
        clutTex0.cpsm = 0x00;
        clutTex0.cld = 1;
        cpu.LoadClut(clutTex0, GSTexClutReg{});
        if (!memory.writeAll(cpuVram.data()) || !memory.clutLoad(0x00, kPalette, 0, 0, 0, 0, 0, false, 1))
        {
            std::cerr << "[vk] draw: initial upload failed (" << memory.error() << ")" << std::endl;
            return false;
        }

        TestDraw::Target *color = gpu.makeTarget(false, 0, kFbw, 0x00, kHeight);
        TestDraw::Target *depth = gpu.makeTarget(true, kZbp * 32u, kFbw, 0x30, kHeight);
        if (color == nullptr || depth == nullptr)
        {
            std::cerr << "[vk] draw: targets failed (" << gpu.error() << ")" << std::endl;
            return false;
        }

        GSDrawState base;
        base.context.frame.fbp = 0;
        base.context.frame.fbw = kFbw;
        base.context.frame.psm = 0x00;
        base.context.scissor.x0 = 0;
        base.context.scissor.y0 = 0;
        base.context.scissor.x1 = kWidth - 1;
        base.context.scissor.y1 = kHeight - 1;
        base.context.zbuf.zbp = kZbp;
        base.context.zbuf.psm = 0x30;
        base.context.zbuf.zmask = true;
        base.context.test = (1ull << 16) | (1ull << 17); // ZTE, ZTST always
        base.colclamp = 1;
        base.prim.type = GS_PRIM_TRIANGLE;
        base.prim.iip = true;

        std::vector<Case> cases;
        auto add = [&](const char *name, auto edit, std::vector<std::vector<GSVertex>> prims)
        {
            Case c{name, base, std::move(prims)};
            edit(c.state);
            cases.push_back(std::move(c));
        };
        const auto none = [](GSDrawState &) {};
        add("flat triangle", [](GSDrawState &s) { s.prim.iip = false; },
            {{vtx(10, 5, 0, 0xFF0000FFu), vtx(200.5f, 20.25f, 0, 0xFF00FF00u), vtx(60.75f, 120, 0, 0x80FF8040u)}});
        add("gouraud triangle", none,
            {{vtx(3, 3, 0, 0xFF0000FFu), vtx(250, 40, 0, 0xFF00FF00u), vtx(100, 127, 0, 0x40FF0000u)},
             {vtx(250, 127, 0, 0x12345678u), vtx(180, 2.5f, 0, 0xFFFFFFFFu), vtx(130.125f, 90, 0, 0x00000000u)}});
        add("sprite, alpha blend",
            [](GSDrawState &s)
            {
                s.prim.type = GS_PRIM_SPRITE;
                s.prim.abe = true;
                s.context.alpha = 0x44; // (Cs - Cd) * As + Cd
            },
            {{vtx(16, 16, 0, 0), vtx(200, 100, 0, 0x403080F0u)}});
        add("subtract, FIX",
            [](GSDrawState &s)
            {
                s.prim.abe = true;
                s.context.alpha = 0xA4ull | (0x60ull << 32); // (Cs - Cd) * FIX, clamped
            },
            {{vtx(0, 0, 0, 0xFF808080u), vtx(255, 0, 0, 0xFFFFFFFFu), vtx(128, 127, 0, 0xFF202020u)}});
        add("blend with destination alpha",
            [](GSDrawState &s)
            {
                s.prim.abe = true;
                s.context.alpha = 0x11; // (Cd - Cs) * Ad + Cs
            },
            {{vtx(5, 120, 0, 0xFF2040FFu), vtx(240, 100, 0, 0x80FF4020u), vtx(120, 8, 0, 0x2000FF00u)}});
        add("T8 texture through the CLUT",
            [&](GSDrawState &s)
            {
                s.prim.type = GS_PRIM_SPRITE;
                s.prim.tme = true;
                s.prim.fst = true;
                s.context.tex0.tbp0 = kT8;
                s.context.tex0.tbw = 2;
                s.context.tex0.psm = 0x13;
                s.context.tex0.tw = 7;
                s.context.tex0.th = 6;
                s.context.tex0.tcc = 1;
                s.context.tex0.tfx = 0; // modulate
                s.context.tex0.cbp = kPalette;
                s.context.tex0.cpsm = 0x00;
                s.context.clamp = 1u | (1u << 2);
                s.textureWidth = 128;
                s.textureHeight = 64;
            },
            {{vtx(20, 10, 0, 0, 0, 0), vtx(148, 74, 0, 0x80808080u, 128, 64)},
             {vtx(150, 60, 0, 0, 10, 5), vtx(250, 125, 0, 0x60A0FF80u, 60, 40)}});
        add("CT32 texture, perspective, bilinear",
            [&](GSDrawState &s)
            {
                s.prim.tme = true;
                s.context.tex0.tbp0 = kCt32Tex;
                s.context.tex0.tbw = 1;
                s.context.tex0.psm = 0x00;
                s.context.tex0.tw = 6;
                s.context.tex0.th = 6;
                s.context.tex0.tcc = 1;
                s.context.tex0.tfx = 1; // decal
                s.context.tex1 = (1ull << 5) | (1ull << 6);
                s.linearFilter = true;
                s.textureWidth = 64;
                s.textureHeight = 64;
            },
            {{vtx(10, 10, 0, 0xFFFFFFFFu, 0.0f, 0.0f, 1.0f), vtx(240, 20, 0, 0xFFFFFFFFu, 0.5f, 0.0f, 0.5f),
              vtx(30, 120, 0, 0xFFFFFFFFu, 0.0f, 2.0f, 2.0f)}});
        add("depth test and write",
            [](GSDrawState &s)
            {
                s.context.zbuf.zmask = false;
                s.context.test = (1ull << 16) | (2ull << 17); // GEQUAL
            },
            {{vtx(10, 10, 0x200000, 0xFF0000FFu), vtx(200, 30, 0x200000, 0xFF0000FFu), vtx(60, 120, 0x200000, 0xFF0000FFu)},
             {vtx(40, 5, 0x100000, 0xFF00FF00u), vtx(250, 60, 0x100000, 0xFF00FF00u), vtx(90, 127, 0x100000, 0xFF00FF00u)},
             {vtx(100, 0, 0x300000, 0xFFFF0000u), vtx(255, 127, 0x300000, 0xFFFF0000u), vtx(0, 100, 0x300000, 0xFFFF0000u)}});
        add("depth, interpolated Z, greater",
            [](GSDrawState &s)
            {
                s.context.zbuf.zmask = false;
                s.context.test = (1ull << 16) | (3ull << 17);
            },
            {{vtx(0, 0, 0x000000, 0xFF0000FFu), vtx(255, 10, 0x3FF000, 0xFF00FF00u), vtx(20, 127, 0x200000, 0xFFFF0000u)}});
        add("alpha test (GEQUAL 0x40, keep)",
            [](GSDrawState &s) { s.context.test = (1ull << 16) | (1ull << 17) | 1u | (5u << 1) | (0x40u << 4); },
            {{vtx(0, 0, 0, 0x00FF00FFu), vtx(255, 64, 0, 0x8000FF00u), vtx(0, 127, 0, 0x30FFFF00u)}});
        add("fog",
            [](GSDrawState &s)
            {
                s.prim.fge = true;
                s.fogR = 0x20;
                s.fogG = 0x80;
                s.fogB = 0xE0;
            },
            {{vtx(5, 5, 0, 0xFFFFFFFFu, 0, 0, 1, 255), vtx(250, 50, 0, 0xFF4080C0u, 0, 0, 1, 0),
              vtx(60, 125, 0, 0xFF808080u, 0, 0, 1, 128)}});
        add("frame mask (green kept)", [](GSDrawState &s) { s.context.frame.fbmsk = 0x0000FF00u; },
            {{vtx(0, 0, 0, 0xFF0000FFu), vtx(255, 0, 0, 0xFFFF00FFu), vtx(128, 127, 0, 0xFF00FFFFu)}});
        add("destination alpha test (DATE)",
            [](GSDrawState &s) { s.context.test = (1ull << 16) | (1ull << 17) | (1ull << 14); },
            {{vtx(0, 0, 0, 0xFFFFFFFFu), vtx(255, 0, 0, 0xFFFFFFFFu), vtx(128, 127, 0, 0xFFFFFFFFu)}});
        add("XY offset",
            [](GSDrawState &s)
            {
                s.context.xyoffset.ofx = 2048u * 16u;
                s.context.xyoffset.ofy = 2048u * 16u;
            },
            {{vtx(2048 + 30, 2048 + 4, 0, 0xFF123456u), vtx(2048 + 220.5f, 2048 + 70, 0, 0xFF654321u),
              vtx(2048 + 10, 2048 + 126, 0, 0xFFABCDEFu)}});
        add("FBA (alpha bit 7 set)", [](GSDrawState &s) { s.context.fba = 1; },
            {{vtx(0, 0, 0, 0x10FF0000u), vtx(255, 0, 0, 0x10FF0000u), vtx(0, 127, 0, 0x10FF0000u)}});

        // The OpenGL renderer, headless, as the reference: Vulkan runs its
        // shaders and should give the same bytes. The CPU renderer is exact
        // GS arithmetic; both GPU renderers differ from it by interpolation.
        const uint32_t savedScale = g_gsGpuScaleRequest.load();
        g_gsGpuScaleRequest.store(1u);
        std::vector<uint8_t> glMemory(vramBytes, 0u);
        GSGpuBackend gl;
        gl.Initialize(glMemory.data(), static_cast<uint32_t>(vramBytes));

        struct Diff
        {
            uint32_t color = 0, depth = 0, other = 0, maxChannel = 0;
            int x = -1, y = -1;
            uint32_t a = 0, b = 0;
            bool same() const { return color == 0 && depth == 0 && other == 0; }
        };
        auto compare = [&](std::vector<uint8_t> &a, std::vector<uint8_t> &b)
        {
            Diff d;
            for (uint32_t y = 0; y < kHeight; ++y)
                for (uint32_t x = 0; x < kWidth; ++x)
                {
                    const uint32_t ga = GSMem::ReadCT32(a.data(), 0, kFbw, x, y);
                    const uint32_t gb = GSMem::ReadCT32(b.data(), 0, kFbw, x, y);
                    if (ga != gb)
                    {
                        if (d.color++ == 0)
                        {
                            d.x = static_cast<int>(x);
                            d.y = static_cast<int>(y);
                            d.a = ga;
                            d.b = gb;
                        }
                        for (int ch = 0; ch < 4; ++ch)
                            d.maxChannel = std::max<uint32_t>(
                                d.maxChannel, static_cast<uint32_t>(std::abs(int((ga >> (ch * 8)) & 0xFF) -
                                                                             int((gb >> (ch * 8)) & 0xFF))));
                    }
                    if (GSMem::ReadZ32(a.data(), kZbp * 32u, kFbw, x, y) != GSMem::ReadZ32(b.data(), kZbp * 32u, kFbw, x, y))
                        ++d.depth;
                }
            // Nothing else in memory may change.
            const size_t frameEnd = kWidth * kHeight * 4u, depthBegin = kZbp * 32u * 256u,
                         depthEnd = depthBegin + kWidth * kHeight * 4u;
            for (size_t i = 0; i < vramBytes; ++i)
                if ((i >= frameEnd && i < depthBegin) || i >= depthEnd)
                    d.other += a[i] != b[i];
            return d;
        };
        auto describe = [](const char *what, const Diff &d)
        {
            char text[200];
            std::snprintf(text, sizeof(text), "%s %u px (max %u/channel, first (%d,%d) %08x vs %08x), %u depth, %u other",
                          what, d.color, d.maxChannel, d.x, d.y, d.a, d.b, d.depth, d.other);
            return std::string(text);
        };

        uint32_t sameAsGl = 0, sameAsCpu = 0;
        for (const Case &c : cases)
        {
            // All three start each case from the same memory: the CPU
            // renderer's (one CT32 1024x1024 upload covers all 4 MB).
            std::vector<uint8_t> linear(vramBytes);
            for (uint32_t y = 0; y < 1024u; ++y)
                for (uint32_t x = 0; x < 1024u; ++x)
                {
                    const uint32_t v = GSMem::ReadCT32(cpuVram.data(), 0, 16, x, y);
                    std::memcpy(&linear[(y * 1024u + x) * 4u], &v, 4);
                }
            GSTransferCommand whole;
            whole.bitbltbuf.dbw = 16;
            whole.trxreg.rrw = 1024;
            whole.trxreg.rrh = 1024;
            whole.direction = 0;
            gl.BeginTransfer(whole);
            gl.UploadImage(linear.data(), static_cast<uint32_t>(linear.size()));
            gl.LoadClut(clutTex0, GSTexClutReg{});
            if (!memory.writeAll(cpuVram.data()) || !gpu.load(*color) || !gpu.load(*depth))
            {
                std::cerr << "[vk] draw: " << c.name << ": load failed (" << gpu.error() << memory.error() << ")"
                          << std::endl;
                g_gsGpuScaleRequest.store(savedScale);
                return false;
            }
            std::vector<Vertex> vertices;
            for (const auto &prim : c.prims)
            {
                GSPrimitiveBatch batch;
                batch.state = c.state;
                batch.vertexCount = static_cast<uint8_t>(prim.size());
                std::copy(prim.begin(), prim.end(), batch.vertices.begin());
                cpu.Submit(batch);
                gl.Submit(batch);
                appendPrimitive(c.state, prim.data(), batch.vertexCount, 1, vertices);
            }
            const DrawSetup setup = describeDraw(c.state, color->width, color->height, 1);
            if (!gpu.draw(*color, setup.useDepth ? depth : nullptr, setup, vertices) || !gpu.resolve(*color) ||
                !gpu.resolve(*depth))
            {
                std::cerr << "[vk] draw: " << c.name << ": failed (" << gpu.error() << ")" << std::endl;
                g_gsGpuScaleRequest.store(savedScale);
                return false;
            }
            std::vector<uint8_t> vkVram, glVram;
            if (!memory.readAll(vkVram))
                return false;
            gl.Flush();
            gl.Sync(GSSyncReason::DebugReadback);
            gl.SnapshotVram(glVram);
            if (glVram.size() != vramBytes)
            {
                std::cerr << "[vk] draw: OpenGL renderer snapshot failed" << std::endl;
                g_gsGpuScaleRequest.store(savedScale);
                return false;
            }

            const Diff vkGl = compare(vkVram, glVram), vkCpu = compare(vkVram, cpuVram),
                       glCpu = compare(glVram, cpuVram);
            sameAsGl += vkGl.same();
            sameAsCpu += vkCpu.same();
            if (!vkGl.same() || std::getenv("PS2X_VK_DRAWTEST_VERBOSE"))
                std::cerr << "[vk] draw: " << c.name << ": " << describe("Vulkan vs GL", vkGl) << "; "
                          << describe("Vulkan vs CPU", vkCpu) << "; " << describe("GL vs CPU", glCpu) << std::endl;
            // The next case starts from the CPU's result.
        }
        g_gsGpuScaleRequest.store(savedScale);
        std::cerr << "[vk] draw: " << cases.size() << " cases: " << sameAsGl << " identical to the OpenGL renderer, "
                  << sameAsCpu << " identical to the CPU renderer" << std::endl;
        return sameAsGl == cases.size();
    }
}

#endif
