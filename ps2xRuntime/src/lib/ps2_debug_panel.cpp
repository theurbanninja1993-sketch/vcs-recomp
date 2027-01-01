#include "runtime/gs/vk/vk_backend.h"
#include <atomic>
#include "ps2_debug_panel.h"
#include "ps2_runtime.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "ps2_log.h"
#include "runtime/ps2_cheats.h"
#include "runtime/ps2_log_capture.h"
#include "runtime/ps2_radio_wheel.h"
#include "runtime/ps2_weapon_wheel.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_crosshair.h"
#include "runtime/ps2_pad.h"
#include "runtime/ps2_prompt_art.h"
#include "runtime/ps2_music_station.h"
#include "runtime/ps2_platform.h"
#include "runtime/ps2_mods.h"
#include "runtime/ps2_menu_style.h"
#include "runtime/ps2_achievements.h"
#include "ps2_memory_search.h"
#include "ps2_smooth_motion_guard.h"

#include <unordered_set>
#include <utility>
#include "Kernel/Syscalls/Helpers/State.h"
#include "Kernel/Stubs/CD.h"
#include "Kernel/Stubs/MemoryCard.h"
#include "Kernel/Stubs/Pad.h"

#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "imgui.h"
#include "rlImGui.h"
// Our patched rlImGui (see CMakeLists.txt) asks this which controller to read.
extern int (*g_ps2xImGuiPadSelector)();
static bool g_padCapture = false; // the Gamepad page waits for a button: it is no menu input
#include "raylib.h"
#endif

#include <algorithm>
#include <map>
#include <bit>
#include <functional>
#include <iterator>
#include <cmath>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <exception>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace
{
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    const char *threadStatusName(EeThreadStatus status)
    {
        switch (status)
        {
        case EeThreadStatus::Running:
            return "RUN";
        case EeThreadStatus::Ready:
            return "READY";
        case EeThreadStatus::Waiting:
            return "WAIT";
        case EeThreadStatus::Suspended:
            return "SUSPEND";
        case EeThreadStatus::WaitingSuspended:
            return "WAITSUSP";
        case EeThreadStatus::Dormant:
            return "DORMANT";
        default:
            return "?";
        }
    }

    const char *waitTypeName(EeWaitReason waitType)
    {
        switch (waitType)
        {
        case EeWaitReason::None:
            return "NONE";
        case EeWaitReason::Sleep:
            return "SLEEP";
        case EeWaitReason::Semaphore:
            return "SEMA";
        case EeWaitReason::EventFlag:
            return "EVENT";
        case EeWaitReason::VSync:
            return "VSYNC";
        case EeWaitReason::External:
            return "EXTERNAL";
        case EeWaitReason::Mpeg:
            return "MPEG";
        default:
            return "?";
        }
    }

    std::string iopRpcSidName(const ps2x::iop::DebugSnapshot &snapshot, uint32_t sid)
    {
        for (const ps2x::iop::DebugService &service : snapshot.services)
        {
            if (service.active && std::find(service.sids.begin(), service.sids.end(), sid) !=
                service.sids.end())
            {
                return service.name;
            }
        }
        return {};
    }

    std::string pressedPadButtons(uint16_t activeLowButtons)
    {
        struct ButtonName
        {
            uint16_t mask;
            const char *name;
        };
        static constexpr ButtonName buttons[] = {
            {1u << 0, "Select"},
            {1u << 1, "L3"},
            {1u << 2, "R3"},
            {1u << 3, "Start"},
            {1u << 4, "Up"},
            {1u << 5, "Right"},
            {1u << 6, "Down"},
            {1u << 7, "Left"},
            {1u << 8, "L2"},
            {1u << 9, "R2"},
            {1u << 10, "L1"},
            {1u << 11, "R1"},
            {1u << 12, "Triangle"},
            {1u << 13, "Circle"},
            {1u << 14, "Cross"},
            {1u << 15, "Square"},
        };

        std::string out;
        for (const ButtonName &button : buttons)
        {
            if ((activeLowButtons & button.mask) == 0u)
            {
                if (!out.empty())
                {
                    out += ", ";
                }
                out += button.name;
            }
        }
        return out.empty() ? std::string("none") : out;
    }

    std::string rpcDebugFlags(uint32_t flags)
    {
        struct FlagName
        {
            uint32_t mask;
            const char *name;
        };
        static constexpr FlagName names[] = {
            {kSifRpcDebugFlagNowait, "nowait"},
            {kSifRpcDebugFlagHandledByHle, "hle"},
            {kSifRpcDebugFlagCallback, "callback"},
            {kSifRpcDebugFlagMissingClient, "bad-client"},
            {kSifRpcDebugFlagServerDispatch, "server"},
            {kSifRpcDebugFlagUnhandled, "unhandled"},
            {kSifRpcDebugFlagFallbackCopy, "fallback-copy"},
            {kSifRpcDebugFlagFallbackZero, "fallback-zero"},
        };

        std::string out;
        for (const FlagName &name : names)
        {
            if ((flags & name.mask) != 0u)
            {
                if (!out.empty())
                {
                    out += ",";
                }
                out += name.name;
            }
        }
        return out;
    }

    std::string rpcPreviewBytes(const uint8_t *bytes, uint32_t count)
    {
        if (!bytes || count == 0u)
        {
            return "";
        }

        std::string out;
        char item[4] = {};
        for (uint32_t i = 0; i < count; ++i)
        {
            std::snprintf(item, sizeof(item), "%02X", bytes[i]);
            if (!out.empty())
            {
                out.push_back(' ');
            }
            out += item;
        }
        return out;
    }

    template <typename T>
    bool readGuestObjectNoThrow(uint8_t *rdram, uint32_t addr, T &out)
    {
        if (!rdram || addr == 0u)
        {
            return false;
        }

        uint8_t *ptr = getMemPtr(rdram, addr);
        if (!ptr)
        {
            return false;
        }

        std::memcpy(&out, ptr, sizeof(T));
        return true;
    }

    const char *primTypeName(GSPrimType type)
    {
        switch (type)
        {
        case GS_PRIM_POINT:
            return "POINT";
        case GS_PRIM_LINE:
            return "LINE";
        case GS_PRIM_LINESTRIP:
            return "LINE_STRIP";
        case GS_PRIM_TRIANGLE:
            return "TRI";
        case GS_PRIM_TRISTRIP:
            return "TRI_STRIP";
        case GS_PRIM_TRIFAN:
            return "TRI_FAN";
        case GS_PRIM_SPRITE:
            return "SPRITE";
        default:
            return "?";
        }
    }

    const char *gsDebugEventKindName(GSDebugEventKind kind)
    {
        switch (kind)
        {
        case GSDebugEventKind::GifTag:
            return "GIF";
        case GSDebugEventKind::Register:
            return "REG";
        case GSDebugEventKind::Draw:
            return "DRAW";
        case GSDebugEventKind::Transfer:
            return "XFER";
        case GSDebugEventKind::Present:
            return "PRESENT";
        default:
            return "?";
        }
    }

    const char *gifFormatName(uint8_t flg)
    {
        switch (flg)
        {
        case GIF_FMT_PACKED:
            return "PACKED";
        case GIF_FMT_REGLIST:
            return "REGLIST";
        case GIF_FMT_IMAGE:
            return "IMAGE";
        case GIF_FMT_DISABLED:
            return "DISABLED";
        default:
            return "?";
        }
    }

    const char *gsRegName(uint8_t reg)
    {
        switch (reg)
        {
        case GS_REG_PRIM:
            return "PRIM";
        case GS_REG_RGBAQ:
            return "RGBAQ";
        case GS_REG_ST:
            return "ST";
        case GS_REG_UV:
            return "UV";
        case GS_REG_XYZF2:
            return "XYZF2";
        case GS_REG_XYZ2:
            return "XYZ2";
        case GS_REG_TEX0_1:
            return "TEX0_1";
        case GS_REG_TEX0_2:
            return "TEX0_2";
        case GS_REG_CLAMP_1:
            return "CLAMP_1";
        case GS_REG_CLAMP_2:
            return "CLAMP_2";
        case GS_REG_XYZF3:
            return "XYZF3";
        case GS_REG_XYZ3:
            return "XYZ3";
        case GS_REG_TEX1_1:
            return "TEX1_1";
        case GS_REG_TEX1_2:
            return "TEX1_2";
        case GS_REG_TEX2_1:
            return "TEX2_1";
        case GS_REG_TEX2_2:
            return "TEX2_2";
        case GS_REG_XYOFFSET_1:
            return "XYOFFSET_1";
        case GS_REG_XYOFFSET_2:
            return "XYOFFSET_2";
        case GS_REG_PRMODECONT:
            return "PRMODECONT";
        case GS_REG_PRMODE:
            return "PRMODE";
        case GS_REG_TEXCLUT:
            return "TEXCLUT";
        case GS_REG_TEXA:
            return "TEXA";
        case GS_REG_SCISSOR_1:
            return "SCISSOR_1";
        case GS_REG_SCISSOR_2:
            return "SCISSOR_2";
        case GS_REG_ALPHA_1:
            return "ALPHA_1";
        case GS_REG_ALPHA_2:
            return "ALPHA_2";
        case GS_REG_TEST_1:
            return "TEST_1";
        case GS_REG_TEST_2:
            return "TEST_2";
        case GS_REG_FBA_1:
            return "FBA_1";
        case GS_REG_FBA_2:
            return "FBA_2";
        case GS_REG_FRAME_1:
            return "FRAME_1";
        case GS_REG_FRAME_2:
            return "FRAME_2";
        case GS_REG_ZBUF_1:
            return "ZBUF_1";
        case GS_REG_ZBUF_2:
            return "ZBUF_2";
        case GS_REG_BITBLTBUF:
            return "BITBLTBUF";
        case GS_REG_TRXPOS:
            return "TRXPOS";
        case GS_REG_TRXREG:
            return "TRXREG";
        case GS_REG_TRXDIR:
            return "TRXDIR";
        case GS_REG_HWREG:
            return "HWREG";
        case GS_REG_SIGNAL:
            return "SIGNAL";
        case GS_REG_FINISH:
            return "FINISH";
        case GS_REG_LABEL:
            return "LABEL";
        default:
            return "?";
        }
    }

    void textHex32(const char *label, uint32_t value)
    {
        ImGui::Text("%s: 0x%08X", label, value);
    }

    void textHex64(const char *label, uint64_t value)
    {
        ImGui::Text("%s: 0x%016llX", label, static_cast<unsigned long long>(value));
    }

    uint32_t readGuestU32NoThrow(uint8_t *rdram, uint32_t addr)
    {
        if (!rdram || addr == 0u)
        {
            return 0u;
        }

        uint8_t *ptr = getMemPtr(rdram, addr);
        if (!ptr)
        {
            return 0u;
        }

        uint32_t value = 0u;
        std::memcpy(&value, ptr, sizeof(value));
        return value;
    }

    std::string pathToString(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return std::string("<empty>");
        }
        return path.string();
    }

    void textPath(const char *label, const std::filesystem::path &path)
    {
        const std::string value = pathToString(path);
        ImGui::Text("%s: %s", label, value.c_str());
    }

    std::filesystem::path makeDebugDumpPath(const char *name, uint32_t frameIndex)
    {
        static uint32_t s_dumpCounter = 0u;
        std::filesystem::path dir = std::filesystem::current_path() / "ps2_debug_dumps";
        std::filesystem::create_directories(dir);

        char fileName[128]{};
        std::snprintf(fileName,
                      sizeof(fileName),
                      "%s_frame_%08X_%04u.txt",
                      name,
                      frameIndex,
                      ++s_dumpCounter);
        return dir / fileName;
    }

    void dumpGsContext(std::ostream &out, const char *label, const GSContext &ctx)
    {
        out << label << "\n";
        out << "  FRAME  fbp=" << ctx.frame.fbp
            << " fbw=" << static_cast<unsigned int>(ctx.frame.fbw)
            << " psm=0x" << std::hex << static_cast<unsigned int>(ctx.frame.psm)
            << " fbmsk=0x" << ctx.frame.fbmsk << std::dec << "\n";
        out << "  ZBUF   zbp=" << ctx.zbuf.zbp
            << " psm=0x" << std::hex << static_cast<unsigned int>(ctx.zbuf.psm) << std::dec
            << " zmask=" << (ctx.zbuf.zmask ? 1u : 0u) << "\n";
        out << "  SCISSOR x=" << ctx.scissor.x0 << ".." << ctx.scissor.x1
            << " y=" << ctx.scissor.y0 << ".." << ctx.scissor.y1 << "\n";
        out << "  TEX0   tbp0=" << ctx.tex0.tbp0
            << " tbw=" << static_cast<unsigned int>(ctx.tex0.tbw)
            << " psm=0x" << std::hex << static_cast<unsigned int>(ctx.tex0.psm) << std::dec
            << " size=" << (1u << ctx.tex0.tw) << "x" << (1u << ctx.tex0.th)
            << " tcc=" << static_cast<unsigned int>(ctx.tex0.tcc)
            << " tfx=" << static_cast<unsigned int>(ctx.tex0.tfx)
            << " cbp=" << ctx.tex0.cbp
            << " cpsm=0x" << std::hex << static_cast<unsigned int>(ctx.tex0.cpsm) << std::dec
            << " csm=" << static_cast<unsigned int>(ctx.tex0.csm)
            << " csa=" << static_cast<unsigned int>(ctx.tex0.csa)
            << " cld=" << static_cast<unsigned int>(ctx.tex0.cld) << "\n";
        out << "  XYOFFSET ofx=" << ctx.xyoffset.ofx << " ofy=" << ctx.xyoffset.ofy << "\n";
        out << "  TEST   0x" << std::hex << std::setw(16) << std::setfill('0') << ctx.test << std::setfill(' ') << std::dec
            << " ATE=" << ((ctx.test >> 0) & 1ull)
            << " ATST=" << ((ctx.test >> 1) & 7ull)
            << " AREF=0x" << std::hex << ((ctx.test >> 4) & 0xffull) << std::dec
            << " AFAIL=" << ((ctx.test >> 12) & 3ull)
            << " DATE=" << ((ctx.test >> 14) & 1ull)
            << " DATM=" << ((ctx.test >> 15) & 1ull)
            << " ZTE=" << ((ctx.test >> 16) & 1ull)
            << " ZTST=" << ((ctx.test >> 17) & 3ull) << "\n";
        out << "  ALPHA  0x" << std::hex << std::setw(16) << std::setfill('0') << ctx.alpha << std::setfill(' ') << std::dec << "\n";
        out << "  TEX1   0x" << std::hex << std::setw(16) << std::setfill('0') << ctx.tex1 << std::setfill(' ') << std::dec << "\n";
        out << "  CLAMP  0x" << std::hex << std::setw(16) << std::setfill('0') << ctx.clamp << std::setfill(' ') << std::dec << "\n";
        out << "  FBA    0x" << std::hex << std::setw(16) << std::setfill('0') << ctx.fba << std::setfill(' ') << std::dec << "\n";
    }

    bool writeGsDebugDump(const std::filesystem::path &path,
                          const GSRegisters &regs,
                          const GSDebugSnapshot &gs,
                          const std::vector<GSDebugHistoryEntry> &history,
                          bool currentFrameOnly,
                          bool drawsOnly,
                          uint32_t latestFrame,
                          std::string &error)
    {
        try
        {
            std::filesystem::create_directories(path.parent_path());
            std::ofstream out(path, std::ios::out | std::ios::trunc);
            if (!out)
            {
                error = "failed to open output file";
                return false;
            }

            out << "PS2 Runtime GS debug dump\n";
            out << "path: " << path.string() << "\n";
            out << "latestFrame: " << latestFrame << "\n";
            out << "filters: currentFrameOnly=" << (currentFrameOnly ? 1u : 0u)
                << " drawsOnly=" << (drawsOnly ? 1u : 0u) << "\n\n";

            out << "[GS private registers]\n";
            out << std::hex << std::setfill('0');
            out << "PMODE    0x" << std::setw(16) << regs.pmode << "\n";
            out << "SMODE2   0x" << std::setw(16) << regs.smode2 << "\n";
            out << "DISPFB1  0x" << std::setw(16) << regs.dispfb1 << "\n";
            out << "DISPLAY1 0x" << std::setw(16) << regs.display1 << "\n";
            out << "DISPFB2  0x" << std::setw(16) << regs.dispfb2 << "\n";
            out << "DISPLAY2 0x" << std::setw(16) << regs.display2 << "\n";
            out << "BGCOLOR  0x" << std::setw(16) << regs.bgcolor << "\n";
            out << "CSR      0x" << std::setw(16) << regs.csr.load() << "\n";
            out << "IMR      0x" << std::setw(16) << regs.imr << "\n";
            out << "BUSDIR   0x" << std::setw(16) << regs.busdir << "\n";
            out << "SIGLBLID 0x" << std::setw(16) << regs.siglblid << "\n\n";
            out << std::dec << std::setfill(' ');

            out << "[GS draw state]\n";
            out << "PRIM type=" << primTypeName(gs.prim.type)
                << " iip=" << gs.prim.iip
                << " tme=" << gs.prim.tme
                << " fge=" << gs.prim.fge
                << " abe=" << gs.prim.abe
                << " aa1=" << gs.prim.aa1
                << " fst=" << gs.prim.fst
                << " ctxt=" << gs.prim.ctxt
                << " fix=" << gs.prim.fix << "\n";
            out << "TEXA ta0=0x" << std::hex << static_cast<unsigned int>(gs.texa.ta0) << std::dec
                << " aem=" << (gs.texa.aem ? 1u : 0u)
                << " ta1=0x" << std::hex << static_cast<unsigned int>(gs.texa.ta1) << std::dec
                << " TEXCLUT cbw=" << gs.texclut.cbw
                << " cou=" << gs.texclut.cou
                << " cov=" << gs.texclut.cov << "\n";
            out << "BITBLT sbp=" << gs.bitbltbuf.sbp
                << " sbw=" << gs.bitbltbuf.sbw
                << " spsm=0x" << std::hex << static_cast<unsigned int>(gs.bitbltbuf.spsm) << std::dec
                << " dbp=" << gs.bitbltbuf.dbp
                << " dbw=" << gs.bitbltbuf.dbw
                << " dpsm=0x" << std::hex << static_cast<unsigned int>(gs.bitbltbuf.dpsm) << std::dec << "\n";
            out << "TRXPOS ss=(" << gs.trxpos.ssax << "," << gs.trxpos.ssay << ")"
                << " ds=(" << gs.trxpos.dsax << "," << gs.trxpos.dsay << ")"
                << " dir=" << gs.trxpos.dir
                << " TRXREG=" << gs.trxreg.rrw << "x" << gs.trxreg.rrh
                << " TRXDIR=" << gs.trxdir
                << " copied=" << gs.transferCopiedPixels << "/" << gs.transferTotalPixels
                << " at=(" << gs.transferX << "," << gs.transferY << ")\n";
            out << "Host presentation has=" << (gs.hasHostPresentationFrame ? 1u : 0u)
                << " size=" << gs.hostPresentationWidth << "x" << gs.hostPresentationHeight
                << " displayFbp=" << gs.hostPresentationDisplayFbp
                << " sourceFbp=" << gs.hostPresentationSourceFbp
                << " preferred=" << (gs.hostPresentationUsedPreferred ? 1u : 0u)
                << " lastDisplayBaseBytes=0x" << std::hex << gs.lastDisplayBaseBytes << std::dec
                << " localToHostPending=" << gs.localToHostPendingBytes << "\n";
            out << "Preferred source has=" << (gs.hasPreferredDisplaySource ? 1u : 0u)
                << " frame fbp=" << gs.preferredDisplaySourceFrame.fbp
                << " fbw=" << gs.preferredDisplaySourceFrame.fbw
                << " psm=0x" << std::hex << static_cast<unsigned int>(gs.preferredDisplaySourceFrame.psm) << std::dec
                << " destFbp=" << gs.preferredDisplayDestFbp << "\n\n";

            out << "[GS context state]\n";
            dumpGsContext(out, "Context 0", gs.ctx[0]);
            dumpGsContext(out, "Context 1", gs.ctx[1]);
            out << "\n";

            out << "[GS history]\n";
            out << "seq\tframe\ttick\tkind\tprim\tctx\tframe\tzbuf\ttest\talpha\ttex0\txy\tz\ta\tdetail\tpresent\n";
            for (auto it = history.rbegin(); it != history.rend(); ++it)
            {
                const GSDebugHistoryEntry &row = *it;
                if (currentFrameOnly && row.frameIndex != latestFrame)
                {
                    continue;
                }
                if (drawsOnly && row.kind != GSDebugEventKind::Draw)
                {
                    continue;
                }

                out << row.seq << '\t'
                    << row.frameIndex << '\t'
                    << row.vsyncTick << '\t'
                    << gsDebugEventKindName(row.kind) << '\t'
                    << primTypeName(row.prim.type) << '\t'
                    << (row.prim.ctxt ? 1u : 0u) << '\t'
                    << "fbp=" << row.frame.fbp << "/fbw=" << static_cast<unsigned int>(row.frame.fbw) << "/psm=0x" << std::hex << static_cast<unsigned int>(row.frame.psm) << std::dec << '\t'
                    << "zbp=" << row.zbuf.zbp << "/psm=0x" << std::hex << static_cast<unsigned int>(row.zbuf.psm) << std::dec << "/m=" << (row.zbuf.zmask ? 1u : 0u) << '\t'
                    << "0x" << std::hex << row.test << std::dec << '\t'
                    << "0x" << std::hex << row.alpha << std::dec << '\t'
                    << "tbp=" << row.tex0.tbp0 << "/psm=0x" << std::hex << static_cast<unsigned int>(row.tex0.psm) << std::dec << "/size=" << (1u << row.tex0.tw) << "x" << (1u << row.tex0.th) << "/cbp=" << row.tex0.cbp << '\t';

                if (row.kind == GSDebugEventKind::Draw)
                {
                    out << row.xMin << ".." << row.xMax << "/" << row.yMin << ".." << row.yMax << '\t'
                        << row.zMin << ".." << row.zMax << '\t'
                        << static_cast<unsigned int>(row.aMin) << ".." << static_cast<unsigned int>(row.aMax) << '\t';
                }
                else
                {
                    out << "-\t-\t-\t";
                }

                if (row.kind == GSDebugEventKind::GifTag)
                {
                    out << gifFormatName(row.gifFlg) << " nloop=" << row.gifNloop << " nreg=" << row.gifNreg << " size=" << row.gifSizeBytes;
                }
                else if (row.kind == GSDebugEventKind::Register)
                {
                    out << gsRegName(row.reg) << "(0x" << std::hex << static_cast<unsigned int>(row.reg) << ")=0x" << row.regValue << std::dec;
                }
                else if (row.kind == GSDebugEventKind::Transfer)
                {
                    out << "TRXDIR=" << row.trxdir << " " << row.trxreg.rrw << "x" << row.trxreg.rrh
                        << " pix=" << row.transferPixels << " sbp=" << row.bitbltbuf.sbp << " dbp=" << row.bitbltbuf.dbp;
                }
                else
                {
                    out << "-";
                }
                out << '\t';
                if (row.kind == GSDebugEventKind::Present)
                {
                    out << row.width << "x" << row.height
                        << " display=" << row.displayFbp
                        << " source=" << row.sourceFbp
                        << " pref=" << (row.usedPreferred ? 1u : 0u);
                }
                else
                {
                    out << "-";
                }
                out << '\n';
            }

            return true;
        }
        catch (const std::exception &ex)
        {
            error = ex.what();
            return false;
        }
    }

    void drawGsContext(const char *label, const GSContext &ctx)
    {
        if (!ImGui::TreeNode(label))
        {
            return;
        }

        ImGui::Text("FRAME fbp=%u fbw=%u psm=0x%02X fbmsk=0x%08X",
                    ctx.frame.fbp,
                    ctx.frame.fbw,
                    static_cast<unsigned int>(ctx.frame.psm),
                    ctx.frame.fbmsk);
        ImGui::Text("ZBUF  zbp=%u psm=0x%02X zmask=%u",
                    ctx.zbuf.zbp,
                    static_cast<unsigned int>(ctx.zbuf.psm),
                    ctx.zbuf.zmask ? 1u : 0u);
        ImGui::Text("SCISSOR x=%u..%u y=%u..%u",
                    ctx.scissor.x0,
                    ctx.scissor.x1,
                    ctx.scissor.y0,
                    ctx.scissor.y1);
        ImGui::Text("TEX0 tbp0=%u tbw=%u psm=0x%02X tw=%u th=%u tcc=%u tfx=%u cbp=%u cpsm=0x%02X csm=%u csa=%u cld=%u",
                    ctx.tex0.tbp0,
                    static_cast<unsigned int>(ctx.tex0.tbw),
                    static_cast<unsigned int>(ctx.tex0.psm),
                    static_cast<unsigned int>(ctx.tex0.tw),
                    static_cast<unsigned int>(ctx.tex0.th),
                    static_cast<unsigned int>(ctx.tex0.tcc),
                    static_cast<unsigned int>(ctx.tex0.tfx),
                    ctx.tex0.cbp,
                    static_cast<unsigned int>(ctx.tex0.cpsm),
                    static_cast<unsigned int>(ctx.tex0.csm),
                    static_cast<unsigned int>(ctx.tex0.csa),
                    static_cast<unsigned int>(ctx.tex0.cld));
        ImGui::Text("XYOFFSET ofx=%u ofy=%u", ctx.xyoffset.ofx, ctx.xyoffset.ofy);
        textHex64("TEST", ctx.test);
        ImGui::SameLine();
        ImGui::Text("ATE=%llu ATST=%llu AREF=0x%02llX AFAIL=%llu DATE=%llu DATM=%llu ZTE=%llu ZTST=%llu",
                    (ctx.test >> 0) & 1ull,
                    (ctx.test >> 1) & 7ull,
                    (ctx.test >> 4) & 0xffull,
                    (ctx.test >> 12) & 3ull,
                    (ctx.test >> 14) & 1ull,
                    (ctx.test >> 15) & 1ull,
                    (ctx.test >> 16) & 1ull,
                    (ctx.test >> 17) & 3ull);
        textHex64("ALPHA", ctx.alpha);
        textHex64("TEX1", ctx.tex1);
        textHex64("CLAMP", ctx.clamp);
        textHex64("FBA", ctx.fba);
        ImGui::TreePop();
    }

    void drawHexDump(uint8_t *rdram, uint32_t startAddr, uint32_t bytes)
    {
        bytes = std::clamp<uint32_t>(bytes, 16u, 0x1000u);
        const uint32_t alignedStart = startAddr & ~0x0fu;
        for (uint32_t off = 0u; off < bytes; off += 16u)
        {
            const uint32_t addr = alignedStart + off;
            uint8_t *ptr = getMemPtr(rdram, addr);
            if (!ptr)
            {
                ImGui::Text("%08X: <invalid>", addr);
                continue;
            }

            char hex[16 * 3 + 1]{};
            char ascii[17]{};
            for (uint32_t i = 0u; i < 16u; ++i)
            {
                const uint8_t b = ptr[i];
                std::snprintf(hex + i * 3, sizeof(hex) - i * 3, "%02X ", b);
                ascii[i] = (b >= 32u && b < 127u) ? static_cast<char>(b) : '.';
            }
            ImGui::Text("%08X: %s |%s|", addr, hex, ascii);
        }
    }

    void drawCpuTab(PS2Runtime &runtime, bool showRegisters)
    {
        const bool executingGuest = runtime.eeScheduler().isExecutingGuest();
        const EeKernelSnapshot schedulerSnapshot = runtime.eeScheduler().snapshot();
        const EeThreadSnapshot *selectedThread = nullptr;
        if (!executingGuest)
        {
            const auto running = std::find_if(schedulerSnapshot.threads.begin(),
                                              schedulerSnapshot.threads.end(),
                                              [&](const EeThreadSnapshot &thread)
                                              { return thread.id == schedulerSnapshot.runningThreadId; });
            if (running != schedulerSnapshot.threads.end())
            {
                selectedThread = &*running;
            }
            else
            {
                const auto blocked = std::find_if(schedulerSnapshot.threads.begin(),
                                                  schedulerSnapshot.threads.end(),
                                                  [](const EeThreadSnapshot &thread)
                                                  { return thread.status != EeThreadStatus::Dormant; });
                if (blocked != schedulerSnapshot.threads.end())
                {
                    selectedThread = &*blocked;
                }
                else if (!schedulerSnapshot.threads.empty())
                {
                    selectedThread = &schedulerSnapshot.threads.front();
                }
            }
        }

        const uint32_t pc = selectedThread ? selectedThread->pc : runtime.m_debugPc.load(std::memory_order_relaxed);
        const uint32_t ra = selectedThread ? selectedThread->ra : runtime.m_debugRa.load(std::memory_order_relaxed);
        const uint32_t sp = selectedThread ? selectedThread->sp : runtime.m_debugSp.load(std::memory_order_relaxed);
        const uint32_t gp = selectedThread ? selectedThread->contextGp : runtime.m_debugGp.load(std::memory_order_relaxed);

        ImGui::Text("Runtime: %s", runtime.isStopRequested() ? "stop requested" : "running");
        ImGui::Text("EE executor: %s", executingGuest ? "guest" : "scheduler");
        if (selectedThread)
        {
            ImGui::SameLine();
            ImGui::TextDisabled("(thread %d: %s/%s)", selectedThread->id, threadStatusName(selectedThread->status), waitTypeName(selectedThread->waitReason));
        }
        ImGui::Separator();
        textHex32("PC", pc);
        ImGui::SameLine();
        textHex32("RA", ra);
        textHex32("SP", sp);
        ImGui::SameLine();
        textHex32("GP", gp);

        if (ImGui::Button("Copy PC/RA/SP/GP"))
        {
            char buf[256]{};
            std::snprintf(buf, sizeof(buf), "pc=0x%08X ra=0x%08X sp=0x%08X gp=0x%08X", pc, ra, sp, gp);
            ImGui::SetClipboardText(buf);
        }

        ImGui::TextDisabled("full context snapshot is best-effort while guest is running");

        if (showRegisters)
        {
            const R5900Context &cpu = runtime.cpu();
            if (ImGui::BeginTable("gpr", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
            {
                ImGui::TableSetupColumn("Reg");
                ImGui::TableSetupColumn("Lo32");
                ImGui::TableSetupColumn("Hi32[1]");
                ImGui::TableSetupColumn("Hi64[2:3]");
                ImGui::TableHeadersRow();
                for (int i = 0; i < 32; ++i)
                {
                    const uint32_t w0 = static_cast<uint32_t>(_mm_extract_epi32(cpu.r[i], 0));
                    const uint32_t w1 = static_cast<uint32_t>(_mm_extract_epi32(cpu.r[i], 1));
                    const uint32_t w2 = static_cast<uint32_t>(_mm_extract_epi32(cpu.r[i], 2));
                    const uint32_t w3 = static_cast<uint32_t>(_mm_extract_epi32(cpu.r[i], 3));
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("r%d", i);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", w0);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", w1);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X_%08X", w3, w2);
                }
                ImGui::EndTable();
            }

            ImGui::SeparatorText("COP0");
            ImGui::Text("Status=0x%08X Cause=0x%08X EPC=0x%08X Count=0x%08X Compare=0x%08X BadVAddr=0x%08X",
                        cpu.cop0_status,
                        cpu.cop0_cause,
                        cpu.cop0_epc,
                        cpu.cop0_count,
                        cpu.cop0_compare,
                        cpu.cop0_badvaddr);
        }
    }

    void drawThreadsTab(PS2Runtime &runtime)
    {
        const EeKernelSnapshot snapshot = runtime.eeScheduler().snapshot();
        ImGui::Text("Threads: %zu running=%d", snapshot.threads.size(), snapshot.runningThreadId);
        ImGui::Text("EE cycle: %llu  slice end: %llu  next event: %llu",
                    static_cast<unsigned long long>(snapshot.eeCycle),
                    static_cast<unsigned long long>(snapshot.sliceEndCycle),
                    static_cast<unsigned long long>(snapshot.nextEventCycle));
        if (ImGui::BeginTable("threads", 15, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 320)))
        {
            ImGui::TableSetupColumn("ID");
            ImGui::TableSetupColumn("Status");
            ImGui::TableSetupColumn("Wait");
            ImGui::TableSetupColumn("WaitId");
            ImGui::TableSetupColumn("PC");
            ImGui::TableSetupColumn("RA");
            ImGui::TableSetupColumn("SP");
            ImGui::TableSetupColumn("Ctx GP");
            ImGui::TableSetupColumn("Entry");
            ImGui::TableSetupColumn("Stack");
            ImGui::TableSetupColumn("GP");
            ImGui::TableSetupColumn("Prio");
            ImGui::TableSetupColumn("Wake");
            ImGui::TableSetupColumn("Susp");
            ImGui::TableSetupColumn("Inv");
            ImGui::TableHeadersRow();
            for (const EeThreadSnapshot &row : snapshot.threads)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.id);
                ImGui::TableNextColumn();
                ImGui::Text("%s", threadStatusName(row.status));
                ImGui::TableNextColumn();
                ImGui::Text("%s", waitTypeName(row.waitReason));
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.waitId);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.pc);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.ra);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.sp);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.contextGp);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.entry);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X/%u", row.stack, row.stackSize);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.gp);
                ImGui::TableNextColumn();
                ImGui::Text("%d/%d", row.currentPriority, row.initialPriority);
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.wakeupCount);
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.suspendCount);
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.invocationDepth);
            }
            ImGui::EndTable();
        }
    }

    void drawKernelTab(PS2Runtime &runtime)
    {
        const EeKernelSnapshot snapshot = runtime.eeScheduler().snapshot();
        ImGui::SeparatorText("Semaphores");
        {
            if (ImGui::BeginTable("semas", 7, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
            {
                ImGui::TableSetupColumn("ID");
                ImGui::TableSetupColumn("Count");
                ImGui::TableSetupColumn("Max");
                ImGui::TableSetupColumn("Init");
                ImGui::TableSetupColumn("Waiters");
                ImGui::TableSetupColumn("Attr");
                ImGui::TableSetupColumn("Deleted");
                ImGui::TableHeadersRow();
                for (const EeSemaphoreSnapshot &sema : snapshot.semaphores)
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", sema.id);
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", sema.count);
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", sema.maxCount);
                    ImGui::TableNextColumn();
                    ImGui::Text("-");
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", sema.waiters);
                    ImGui::TableNextColumn();
                    ImGui::Text("-");
                    ImGui::TableNextColumn();
                    ImGui::Text("0");
                }
                ImGui::EndTable();
            }
        }

        ImGui::SeparatorText("Event flags");
        {
            if (ImGui::BeginTable("evf", 6, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
            {
                ImGui::TableSetupColumn("ID");
                ImGui::TableSetupColumn("Bits");
                ImGui::TableSetupColumn("Init");
                ImGui::TableSetupColumn("Waiters");
                ImGui::TableSetupColumn("Attr");
                ImGui::TableSetupColumn("Deleted");
                ImGui::TableHeadersRow();
                for (const EeEventFlagSnapshot &evf : snapshot.eventFlags)
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", evf.id);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", evf.bits);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", evf.initBits);
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", evf.waiters);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", evf.attr);
                    ImGui::TableNextColumn();
                    ImGui::Text("0");
                }
                ImGui::EndTable();
            }
        }
    }

    void drawIopTab(PS2Runtime &runtime)
    {
        uint8_t *rdram = runtime.memory().getRDRAM();
        const ps2x::iop::DebugSnapshot iopSnapshot = runtime.iopDebugSnapshot();

        struct ModuleRow
        {
            int32_t id = 0;
            std::string path;
            std::string pathKey;
            uint32_t refCount = 0;
            bool loaded = false;
        };

        std::vector<ModuleRow> modules;
        uint32_t moduleLogCount = 0;
        int32_t nextModuleId = 0;
        {
            std::lock_guard<std::mutex> lock(g_sif_module_mutex);
            modules.reserve(g_sif_modules_by_id.size());
            for (const auto &[id, record] : g_sif_modules_by_id)
            {
                ModuleRow row{};
                row.id = id;
                row.path = record.path;
                row.pathKey = record.pathKey;
                row.refCount = record.refCount;
                row.loaded = record.loaded;
                modules.push_back(std::move(row));
            }
            moduleLogCount = g_sif_module_log_count;
            nextModuleId = g_next_sif_module_id;
        }
        std::sort(modules.begin(), modules.end(), [](const ModuleRow &a, const ModuleRow &b)
                  { return a.id < b.id; });

        struct RpcServerRow
        {
            uint32_t sid = 0;
            uint32_t sdPtr = 0;
            bool readable = false;
            t_SifRpcServerData sd{};
        };

        struct RpcClientRow
        {
            uint32_t clientPtr = 0;
            bool busy = false;
            uint32_t lastRpc = 0;
            uint32_t sid = 0;
            bool readable = false;
            t_SifRpcClientData cd{};
        };

        std::vector<RpcServerRow> servers;
        std::vector<RpcClientRow> clients;
        bool rpcInitialized = false;
        uint32_t rpcNextId = 0;
        uint32_t rpcPacketIndex = 0;
        uint32_t rpcServerIndex = 0;
        uint32_t rpcActiveQueue = 0;
        {
            std::lock_guard<std::mutex> lock(g_rpc_mutex);
            rpcInitialized = g_rpc_initialized;
            rpcNextId = g_rpc_next_id;
            rpcPacketIndex = g_rpc_packet_index;
            rpcServerIndex = g_rpc_server_index;
            rpcActiveQueue = g_rpc_active_queue;
            servers.reserve(g_rpc_servers.size());
            for (const auto &[sid, state] : g_rpc_servers)
            {
                RpcServerRow row{};
                row.sid = sid;
                row.sdPtr = state.sd_ptr;
                row.readable = readGuestObjectNoThrow(rdram, state.sd_ptr, row.sd);
                servers.push_back(row);
            }

            clients.reserve(g_rpc_clients.size());
            for (const auto &[clientPtr, state] : g_rpc_clients)
            {
                RpcClientRow row{};
                row.clientPtr = clientPtr;
                row.busy = state.busy;
                row.lastRpc = state.last_rpc;
                row.sid = state.sid;
                row.readable = readGuestObjectNoThrow(rdram, clientPtr, row.cd);
                clients.push_back(row);
            }
        }
        std::sort(servers.begin(), servers.end(), [](const RpcServerRow &a, const RpcServerRow &b)
                  { return a.sid < b.sid; });
        std::sort(clients.begin(), clients.end(), [](const RpcClientRow &a, const RpcClientRow &b)
                  { return a.clientPtr < b.clientPtr; });

        auto hasServer = [&](uint32_t sid)
        {
            return std::any_of(servers.begin(), servers.end(), [sid](const RpcServerRow &row)
                               { return row.sid == sid; });
        };

        ImGui::SeparatorText("IOP / SIF modules");
        ImGui::Text("Tracked modules: %zu loaded=%zu nextId=%d moduleLogs=%u",
                    modules.size(),
                    static_cast<size_t>(std::count_if(modules.begin(), modules.end(), [](const ModuleRow &row)
                                                      { return row.loaded; })),
                    nextModuleId,
                    moduleLogCount);
        ImGui::TextDisabled("This table is fed by SifLoadModule/SifLoadModuleBuffer/SifStopModule tracking.");

        if (ImGui::BeginTable("iop_modules", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 180)))
        {
            ImGui::TableSetupColumn("ID");
            ImGui::TableSetupColumn("Loaded");
            ImGui::TableSetupColumn("Refs");
            ImGui::TableSetupColumn("Key");
            ImGui::TableSetupColumn("Path");
            ImGui::TableHeadersRow();
            for (const ModuleRow &row : modules)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.id);
                ImGui::TableNextColumn();
                ImGui::Text("%s", row.loaded ? "yes" : "no");
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.refCount);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.pathKey.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.path.c_str());
            }
            ImGui::EndTable();
        }

        ImGui::SeparatorText("ps2xIOP HLE services");
        if (ImGui::BeginTable("iop_hle_services", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
        {
            ImGui::TableSetupColumn("Service");
            ImGui::TableSetupColumn("Active");
            ImGui::TableSetupColumn("SID");
            ImGui::TableSetupColumn("EE server");
            ImGui::TableSetupColumn("Metrics");
            ImGui::TableHeadersRow();
            for (const ps2x::iop::DebugService &service : iopSnapshot.services)
            {
                if (service.sids.empty())
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(service.name.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(service.active ? "yes" : "no");
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted("-");
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted("-");
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", service.metrics.size());
                    continue;
                }

                for (const uint32_t sid : service.sids)
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(service.name.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(service.active ? "yes" : "no");
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", sid);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(hasServer(sid) ? "yes" : "no");
                    ImGui::TableNextColumn();
                    if (service.metrics.empty())
                    {
                        ImGui::TextUnformatted("-");
                    }
                    else
                    {
                        std::string metrics;
                        for (const ps2x::iop::DebugMetric &metric : service.metrics)
                        {
                            if (!metrics.empty())
                            {
                                metrics += ", ";
                            }
                            std::ostringstream value;
                            value << metric.name << "=";
                            if (metric.hexadecimal)
                            {
                                value << "0x" << std::hex << metric.value;
                            }
                            else
                            {
                                value << std::dec << metric.value;
                            }
                            metrics += value.str();
                        }
                        ImGui::TextUnformatted(metrics.c_str());
                    }
                }
            }
            ImGui::EndTable();
        }

        for (const std::string &diagnostic : iopSnapshot.diagnostics)
        {
            ImGui::TextDisabled("%s", diagnostic.c_str());
        }

        ImGui::SeparatorText("SIF RPC state");
        ImGui::Text("initialized=%u servers=%zu clients=%zu nextId=%u packetIndex=%u serverIndex=%u activeQueue=0x%08X",
                    rpcInitialized ? 1u : 0u,
                    servers.size(),
                    clients.size(),
                    rpcNextId,
                    rpcPacketIndex,
                    rpcServerIndex,
                    rpcActiveQueue);

        if (ImGui::BeginTable("rpc_servers", 10, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 180)))
        {
            ImGui::TableSetupColumn("SID");
            ImGui::TableSetupColumn("Name");
            ImGui::TableSetupColumn("sd*");
            ImGui::TableSetupColumn("func");
            ImGui::TableSetupColumn("buf");
            ImGui::TableSetupColumn("size");
            ImGui::TableSetupColumn("cfunc");
            ImGui::TableSetupColumn("queue");
            ImGui::TableSetupColumn("recv");
            ImGui::TableSetupColumn("rpc#");
            ImGui::TableHeadersRow();
            for (const RpcServerRow &row : servers)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.sid);
                ImGui::TableNextColumn();
                const std::string serviceName = iopRpcSidName(iopSnapshot, row.sid);
                ImGui::TextUnformatted(serviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.sdPtr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.sd.func : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.sd.buf : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.readable ? row.sd.size : 0);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.sd.cfunc : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.sd.base : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X/%d", row.readable ? row.sd.recvbuf : 0u, row.readable ? row.sd.rsize : 0);
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.readable ? row.sd.rpc_number : 0);
            }
            ImGui::EndTable();
        }

        if (ImGui::BeginTable("rpc_clients", 9, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 160)))
        {
            ImGui::TableSetupColumn("client*");
            ImGui::TableSetupColumn("SID");
            ImGui::TableSetupColumn("Name");
            ImGui::TableSetupColumn("Busy");
            ImGui::TableSetupColumn("LastRpc");
            ImGui::TableSetupColumn("cmd");
            ImGui::TableSetupColumn("buf");
            ImGui::TableSetupColumn("cbuf");
            ImGui::TableSetupColumn("server*");
            ImGui::TableHeadersRow();
            for (const RpcClientRow &row : clients)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.clientPtr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.sid);
                ImGui::TableNextColumn();
                const std::string serviceName = iopRpcSidName(iopSnapshot, row.sid);
                ImGui::TextUnformatted(serviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.busy ? 1u : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.lastRpc);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.cd.command : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.cd.buf : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.cd.cbuf : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.cd.server : 0u);
            }
            ImGui::EndTable();
        }
    }

    void drawRpcHistoryTab(PS2Runtime &runtime)
    {
        const ps2x::iop::DebugSnapshot iopSnapshot = runtime.iopDebugSnapshot();
        std::vector<SifRpcDebugEvent> events;
        uint64_t nextSeq = 0;
        {
            std::lock_guard<std::mutex> lock(g_rpc_mutex);
            nextSeq = g_sif_rpc_debug_next_seq;
            events.reserve(kSifRpcDebugHistoryCount);
            for (size_t i = 0; i < kSifRpcDebugHistoryCount; ++i)
            {
                const SifRpcDebugEvent &event = g_sif_rpc_debug_history[i];
                if (event.seq != 0u)
                {
                    events.push_back(event);
                }
            }
        }
        std::sort(events.begin(), events.end(), [](const SifRpcDebugEvent &a, const SifRpcDebugEvent &b)
                  { return a.seq > b.seq; });

        ImGui::Text("RPC events: %zu captured, nextSeq=%llu", events.size(), static_cast<unsigned long long>(nextSeq));
        ImGui::TextDisabled("Ring buffer fed by SifInitRpc/SifBindRpc/SifRegisterRpc/SifCallRpc.");

        static bool onlyCalls = false;
        static bool hideBindNoise = false;
        ImGui::Checkbox("Only CallRpc", &onlyCalls);
        ImGui::SameLine();
        ImGui::Checkbox("Hide bind/register/init", &hideBindNoise);

        ImGui::SeparatorText("IOP/RPC tracer");
        ImGui::TextDisabled("Unhandled rows are RPC calls that no HLE service or EE server callback consumed; the runtime used copy/zero fallback.");
        static bool tracerOnlyUnhandled = true;
        ImGui::Checkbox("Only unhandled", &tracerOnlyUnhandled);
        if (ImGui::BeginTable("iop_rpc_tracer", 9,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0, 220)))
        {
            ImGui::TableSetupColumn("Seq");
            ImGui::TableSetupColumn("SID");
            ImGui::TableSetupColumn("Name");
            ImGui::TableSetupColumn("Rpc#");
            ImGui::TableSetupColumn("PC");
            ImGui::TableSetupColumn("Send");
            ImGui::TableSetupColumn("Recv");
            ImGui::TableSetupColumn("Send[0..15]");
            ImGui::TableSetupColumn("Recv[0..15]");
            ImGui::TableHeadersRow();

            for (const SifRpcDebugEvent &event : events)
            {
                const char *op = event.op ? event.op : "";
                if (std::strcmp(op, "CallRpc") != 0)
                {
                    continue;
                }
                const bool unhandled = (event.flags & kSifRpcDebugFlagUnhandled) != 0u;
                if (tracerOnlyUnhandled && !unhandled)
                {
                    continue;
                }

                const std::string sendPreview = rpcPreviewBytes(event.sendPreview, event.sendPreviewSize);
                const std::string recvPreview = rpcPreviewBytes(event.recvPreview, event.recvPreviewSize);

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(event.seq));
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.sid);
                ImGui::TableNextColumn();
                const std::string serviceName = iopRpcSidName(iopSnapshot, event.sid);
                ImGui::TextUnformatted(serviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.rpcNum);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.pc);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X/%u", event.sendBuf, event.sendSize);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X/%u", event.recvBuf, event.recvSize);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(sendPreview.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(recvPreview.c_str());
            }
            ImGui::EndTable();
        }

        if (ImGui::BeginTable("rpc_history", 20,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0, 360)))
        {
            ImGui::TableSetupColumn("Seq");
            ImGui::TableSetupColumn("Op");
            ImGui::TableSetupColumn("TID");
            ImGui::TableSetupColumn("PC");
            ImGui::TableSetupColumn("RA");
            ImGui::TableSetupColumn("SID");
            ImGui::TableSetupColumn("Name");
            ImGui::TableSetupColumn("Rpc#");
            ImGui::TableSetupColumn("Client");
            ImGui::TableSetupColumn("Server");
            ImGui::TableSetupColumn("Send");
            ImGui::TableSetupColumn("SSize");
            ImGui::TableSetupColumn("Recv");
            ImGui::TableSetupColumn("RSize");
            ImGui::TableSetupColumn("ResultPtr");
            ImGui::TableSetupColumn("Mode");
            ImGui::TableSetupColumn("EndFunc");
            ImGui::TableSetupColumn("EndParam");
            ImGui::TableSetupColumn("Sema");
            ImGui::TableSetupColumn("Flags");
            ImGui::TableHeadersRow();

            for (const SifRpcDebugEvent &event : events)
            {
                const char *op = event.op ? event.op : "";
                if (onlyCalls && std::strcmp(op, "CallRpc") != 0)
                {
                    continue;
                }
                if (hideBindNoise && std::strcmp(op, "CallRpc") != 0)
                {
                    continue;
                }

                const std::string flags = rpcDebugFlags(event.flags);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(event.seq));
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(op);
                ImGui::TableNextColumn();
                ImGui::Text("%u", event.threadId);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.pc);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.ra);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.sid);
                ImGui::TableNextColumn();
                const std::string serviceName = iopRpcSidName(iopSnapshot, event.sid);
                ImGui::TextUnformatted(serviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.rpcNum);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.clientPtr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.serverPtr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.sendBuf);
                ImGui::TableNextColumn();
                ImGui::Text("%u", event.sendSize);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.recvBuf);
                ImGui::TableNextColumn();
                ImGui::Text("%u", event.recvSize);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.resultPtr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.mode);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.endFunc);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.endParam);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.semaId);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(flags.c_str());
            }
            ImGui::EndTable();
        }
    }

    void drawPadBytes(const uint8_t *data, size_t size)
    {
        char bytes[3 * 32 + 1]{};
        const size_t count = std::min<size_t>(size, 32u);
        for (size_t i = 0; i < count; ++i)
        {
            std::snprintf(bytes + (i * 3), sizeof(bytes) - (i * 3), "%02X ", data[i]);
        }
        ImGui::TextUnformatted(bytes);
    }

    void drawPadTab()
    {
        const ps2_stubs::PadDebugSnapshot snapshot = ps2_stubs::getPadDebugSnapshot();

        ImGui::SeparatorText("PAD global state");
        ImGui::Text("override=%u readLogCount=%d", snapshot.overrideEnabled ? 1u : 0u, snapshot.readLogCount);
        ImGui::SameLine();
        ImGui::Text("override buttons=0x%04X lx=%u ly=%u rx=%u ry=%u",
                    snapshot.overrideButtons,
                    snapshot.overrideLx,
                    snapshot.overrideLy,
                    snapshot.overrideRx,
                    snapshot.overrideRy);
        ImGui::Text("override pressed: %s", pressedPadButtons(snapshot.overrideButtons).c_str());

        if (ImGui::BeginTable("pad_ports", 15, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
        {
            ImGui::TableSetupColumn("Port");
            ImGui::TableSetupColumn("Slot");
            ImGui::TableSetupColumn("Open");
            ImGui::TableSetupColumn("Mode");
            ImGui::TableSetupColumn("Pressure");
            ImGui::TableSetupColumn("Req");
            ImGui::TableSetupColumn("DMA");
            ImGui::TableSetupColumn("Read#");
            ImGui::TableSetupColumn("ReadAddr");
            ImGui::TableSetupColumn("Source");
            ImGui::TableSetupColumn("Buttons raw");
            ImGui::TableSetupColumn("Pressed");
            ImGui::TableSetupColumn("LX/LY");
            ImGui::TableSetupColumn("RX/RY");
            ImGui::TableSetupColumn("Mask");
            ImGui::TableHeadersRow();

            for (size_t port = 0; port < ps2_stubs::kPadDebugPortCount; ++port)
            {
                for (size_t slot = 0; slot < ps2_stubs::kPadDebugSlotCount; ++slot)
                {
                    const ps2_stubs::PadDebugPortSnapshot &row = snapshot.ports[port][slot];
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", port);
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", slot);
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", row.open ? 1u : 0u);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(row.analogMode ? "analog" : "digital");
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", row.pressureEnabled ? 1u : 0u);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", row.reqState);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", row.dmaAddr);
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", row.readCount);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", row.lastReadDataAddr);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(row.lastUsedOverride ? "override" : (row.lastUsedBackend ? "backend" : "fallback"));
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%04X", row.lastButtons);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(pressedPadButtons(row.lastButtons).c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%u/%u", row.lx, row.ly);
                    ImGui::TableNextColumn();
                    ImGui::Text("%u/%u", row.rx, row.ry);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%04X", row.buttonMask);
                }
            }
            ImGui::EndTable();
        }

        ImGui::SeparatorText("Last scePadRead bytes");
        for (size_t port = 0; port < ps2_stubs::kPadDebugPortCount; ++port)
        {
            for (size_t slot = 0; slot < ps2_stubs::kPadDebugSlotCount; ++slot)
            {
                const ps2_stubs::PadDebugPortSnapshot &row = snapshot.ports[port][slot];
                ImGui::Text("port=%zu slot=%zu ok=%u data:", port, slot, row.lastReadOk ? 1u : 0u);
                ImGui::SameLine();
                drawPadBytes(row.lastData, ps2_stubs::kPadDebugDataSize);
            }
        }

        ImGui::SeparatorText("PS2 active-low button layout");
        ImGui::TextUnformatted("byte[2:3] raw is active-low: 0 means pressed, 1 means released.");
        ImGui::TextUnformatted("bits: Select,L3,R3,Start,Up,Right,Down,Left,L2,R2,L1,R1,Triangle,Circle,Cross,Square");
    }

    void drawGsTab(PS2Runtime &runtime)
    {
        GSRegisters &regs = runtime.memory().gs();
        const GSDebugSnapshot gs = runtime.gs().getDebugSnapshot();

        ImGui::SeparatorText("GS private registers");
        if (ImGui::BeginTable("gspriv", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
        {
            auto row64 = [](const char *name, uint64_t value)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(name);
                ImGui::TableNextColumn();
                ImGui::Text("0x%016llX", static_cast<unsigned long long>(value));
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(value));
                ImGui::TableNextColumn();
                ImGui::Text("lo=0x%08X hi=0x%08X", static_cast<uint32_t>(value), static_cast<uint32_t>(value >> 32));
            };
            ImGui::TableSetupColumn("Reg");
            ImGui::TableSetupColumn("Hex64");
            ImGui::TableSetupColumn("Dec");
            ImGui::TableSetupColumn("Split");
            ImGui::TableHeadersRow();
            row64("PMODE", regs.pmode);
            row64("SMODE2", regs.smode2);
            row64("DISPFB1", regs.dispfb1);
            row64("DISPLAY1", regs.display1);
            row64("DISPFB2", regs.dispfb2);
            row64("DISPLAY2", regs.display2);
            row64("BGCOLOR", regs.bgcolor);
            row64("CSR", regs.csr.load());
            row64("IMR", regs.imr);
            row64("BUSDIR", regs.busdir);
            row64("SIGLBLID", regs.siglblid);
            ImGui::EndTable();
        }

        ImGui::SeparatorText("GS draw state");
        ImGui::Text("PRIM type=%s iip=%u tme=%u fge=%u abe=%u aa1=%u fst=%u ctxt=%u fix=%u",
                    primTypeName(gs.prim.type), gs.prim.iip, gs.prim.tme, gs.prim.fge, gs.prim.abe,
                    gs.prim.aa1, gs.prim.fst, gs.prim.ctxt, gs.prim.fix);
        ImGui::Text("TEXA ta0=0x%02X aem=%u ta1=0x%02X | TEXCLUT cbw=%u cou=%u cov=%u",
                    gs.texa.ta0, gs.texa.aem ? 1u : 0u, gs.texa.ta1, gs.texclut.cbw, gs.texclut.cou, gs.texclut.cov);
        ImGui::Text("BITBLT sbp=%u sbw=%u spsm=0x%02X dbp=%u dbw=%u dpsm=0x%02X",
                    gs.bitbltbuf.sbp, gs.bitbltbuf.sbw, gs.bitbltbuf.spsm, gs.bitbltbuf.dbp, gs.bitbltbuf.dbw, gs.bitbltbuf.dpsm);
        ImGui::Text("TRXPOS ss=(%u,%u) ds=(%u,%u) dir=%u | TRXREG %ux%u TRXDIR=%u copied=%u/%u at=(%u,%u)",
                    gs.trxpos.ssax, gs.trxpos.ssay, gs.trxpos.dsax, gs.trxpos.dsay, gs.trxpos.dir,
                    gs.trxreg.rrw, gs.trxreg.rrh, gs.trxdir, gs.transferCopiedPixels, gs.transferTotalPixels,
                    gs.transferX, gs.transferY);
        ImGui::Text("Host presentation: has=%u size=%ux%u displayFbp=%u sourceFbp=%u preferred=%u lastDisplayBaseBytes=0x%08X localToHostPending=%zu",
                    gs.hasHostPresentationFrame ? 1u : 0u,
                    gs.hostPresentationWidth,
                    gs.hostPresentationHeight,
                    gs.hostPresentationDisplayFbp,
                    gs.hostPresentationSourceFbp,
                    gs.hostPresentationUsedPreferred ? 1u : 0u,
                    gs.lastDisplayBaseBytes,
                    gs.localToHostPendingBytes);
        ImGui::Text("Preferred source: has=%u frame fbp=%u fbw=%u psm=0x%02X destFbp=%u",
                    gs.hasPreferredDisplaySource ? 1u : 0u,
                    gs.preferredDisplaySourceFrame.fbp,
                    gs.preferredDisplaySourceFrame.fbw,
                    gs.preferredDisplaySourceFrame.psm,
                    gs.preferredDisplayDestFbp);

        drawGsContext("Context 0", gs.ctx[0]);
        drawGsContext("Context 1", gs.ctx[1]);

        ImGui::SeparatorText("GS history");
        bool gsHistoryPaused = runtime.gs().isDebugHistoryPaused();
        std::vector<GSDebugHistoryEntry> history = runtime.gs().getDebugHistory();
        uint32_t latestFrame = 0u;
        if (!history.empty())
        {
            latestFrame = history.back().frameIndex;
        }

        static bool s_gsHistoryCurrentFrameOnly = false;
        static bool s_gsHistoryDrawsOnly = false;
        static std::string s_lastGsDumpPath;
        static std::string s_lastGsDumpError;

        ImGui::Text("Ring entries: %zu / 512%s", history.size(), gsHistoryPaused ? " (paused)" : "");
        ImGui::SameLine();
        if (ImGui::Button("Clear GS history"))
        {
            runtime.gs().clearDebugHistory();
            history.clear();
            latestFrame = 0u;
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Pause capture", &gsHistoryPaused))
        {
            runtime.gs().setDebugHistoryPaused(gsHistoryPaused);
        }
        ImGui::SameLine();
        if (ImGui::Button("Dump GS TXT"))
        {
            s_lastGsDumpError.clear();
            const std::filesystem::path dumpPath = makeDebugDumpPath("gs_history", latestFrame);
            if (writeGsDebugDump(dumpPath, regs, gs, history, s_gsHistoryCurrentFrameOnly, s_gsHistoryDrawsOnly, latestFrame, s_lastGsDumpError))
            {
                s_lastGsDumpPath = dumpPath.string();
                ImGui::SetClipboardText(s_lastGsDumpPath.c_str());
            }
            else
            {
                s_lastGsDumpPath.clear();
            }
        }
        if (gsHistoryPaused)
        {
            ImGui::SameLine();
            ImGui::TextDisabled("history capture stopped");
        }

        ImGui::Checkbox("Current frame only", &s_gsHistoryCurrentFrameOnly);
        ImGui::SameLine();
        ImGui::Checkbox("Draws only", &s_gsHistoryDrawsOnly);
        if (!s_lastGsDumpPath.empty())
        {
            ImGui::TextDisabled("Last dump copied to clipboard: %s", s_lastGsDumpPath.c_str());
        }
        if (!s_lastGsDumpError.empty())
        {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "Dump failed: %s", s_lastGsDumpError.c_str());
        }

        if (ImGui::BeginTable("gs_history", 16, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX, ImVec2(0, 260)))
        {
            ImGui::TableSetupColumn("Seq");
            ImGui::TableSetupColumn("Frame");
            ImGui::TableSetupColumn("Tick");
            ImGui::TableSetupColumn("Kind");
            ImGui::TableSetupColumn("Prim");
            ImGui::TableSetupColumn("Ctx");
            ImGui::TableSetupColumn("FBP/PSM");
            ImGui::TableSetupColumn("ZBP/PSM");
            ImGui::TableSetupColumn("TEST");
            ImGui::TableSetupColumn("ALPHA");
            ImGui::TableSetupColumn("TEX0");
            ImGui::TableSetupColumn("XY");
            ImGui::TableSetupColumn("Z");
            ImGui::TableSetupColumn("A");
            ImGui::TableSetupColumn("GIF/REG/XFER");
            ImGui::TableSetupColumn("Present");
            ImGui::TableHeadersRow();

            for (auto it = history.rbegin(); it != history.rend(); ++it)
            {
                const GSDebugHistoryEntry &row = *it;
                if (s_gsHistoryCurrentFrameOnly && row.frameIndex != latestFrame)
                {
                    continue;
                }
                if (s_gsHistoryDrawsOnly && row.kind != GSDebugEventKind::Draw)
                {
                    continue;
                }

                const uint64_t test = row.test;
                const uint64_t alpha = row.alpha;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(row.seq));
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.frameIndex);
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(row.vsyncTick));
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(gsDebugEventKindName(row.kind));
                ImGui::TableNextColumn();
                ImGui::Text("%s", primTypeName(row.prim.type));
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.prim.ctxt ? 1u : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("%u/%u/0x%02X", row.frame.fbp, row.frame.fbw, row.frame.psm);
                ImGui::TableNextColumn();
                ImGui::Text("%u/0x%02X m=%u", row.zbuf.zbp, row.zbuf.psm, row.zbuf.zmask ? 1u : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("ATE=%llu ATST=%llu AREF=%02llX AFAIL=%llu ZTE=%llu ZTST=%llu",
                            (test >> 0) & 1ull,
                            (test >> 1) & 7ull,
                            (test >> 4) & 0xffull,
                            (test >> 12) & 3ull,
                            (test >> 16) & 1ull,
                            (test >> 17) & 3ull);
                ImGui::TableNextColumn();
                ImGui::Text("0x%016llX", static_cast<unsigned long long>(alpha));
                ImGui::TableNextColumn();
                ImGui::Text("tbp=%u psm=0x%02X %ux%u cbp=%u cpsm=0x%02X",
                            row.tex0.tbp0,
                            row.tex0.psm,
                            1u << row.tex0.tw,
                            1u << row.tex0.th,
                            row.tex0.cbp,
                            row.tex0.cpsm);
                ImGui::TableNextColumn();
                if (row.kind == GSDebugEventKind::Draw)
                    ImGui::Text("%.1f..%.1f / %.1f..%.1f", row.xMin, row.xMax, row.yMin, row.yMax);
                else
                    ImGui::TextUnformatted("-");
                ImGui::TableNextColumn();
                if (row.kind == GSDebugEventKind::Draw)
                    ImGui::Text("%.0f..%.0f", row.zMin, row.zMax);
                else
                    ImGui::TextUnformatted("-");
                ImGui::TableNextColumn();
                if (row.kind == GSDebugEventKind::Draw)
                    ImGui::Text("%u..%u", row.aMin, row.aMax);
                else
                    ImGui::TextUnformatted("-");
                ImGui::TableNextColumn();
                if (row.kind == GSDebugEventKind::GifTag)
                {
                    ImGui::Text("%s nloop=%u nreg=%u size=%u", gifFormatName(row.gifFlg), row.gifNloop, row.gifNreg, row.gifSizeBytes);
                }
                else if (row.kind == GSDebugEventKind::Register)
                {
                    ImGui::Text("%s(0x%02X)=0x%016llX", gsRegName(row.reg), row.reg, static_cast<unsigned long long>(row.regValue));
                }
                else if (row.kind == GSDebugEventKind::Transfer)
                {
                    ImGui::Text("TRXDIR=%u %ux%u pix=%u sbp=%u dbp=%u", row.trxdir, row.trxreg.rrw, row.trxreg.rrh, row.transferPixels, row.bitbltbuf.sbp, row.bitbltbuf.dbp);
                }
                else
                {
                    ImGui::TextUnformatted("-");
                }
                ImGui::TableNextColumn();
                if (row.kind == GSDebugEventKind::Present)
                {
                    ImGui::Text("%ux%u display=%u source=%u pref=%u", row.width, row.height, row.displayFbp, row.sourceFbp, row.usedPreferred ? 1u : 0u);
                }
                else
                {
                    ImGui::TextUnformatted("-");
                }
            }
            ImGui::EndTable();
        }
    }

    void drawFileCdTab(PS2Runtime &runtime)
    {
        (void)runtime;

        const PS2Runtime::IoPaths &ioPaths = PS2Runtime::getIoPaths();
        ImGui::SeparatorText("Runtime IO paths");
        textPath("ELF", ioPaths.elfPath);
        textPath("ELF dir", ioPaths.elfDirectory);
        textPath("Host root", ioPaths.hostRoot);
        textPath("CD root", ioPaths.cdRoot);
        textPath("CD image", ioPaths.cdImage);
        textPath("MC root", ioPaths.mcRoot);

        bool pathsInitialized = false;
        std::filesystem::path hostBase;
        std::filesystem::path cdromBase;
        std::filesystem::path hostCwd;
        std::filesystem::path cdromCwd;
        std::string cwdDevice;
        {
            std::lock_guard<std::mutex> lock(g_ps2_path_mutex);
            pathsInitialized = g_ps2_paths_initialized;
            hostBase = g_host_base;
            cdromBase = g_cdrom_base;
            hostCwd = g_host_cwd;
            cdromCwd = g_cdrom_cwd;
            cwdDevice = g_ps2_cwd_device;
        }

        ImGui::SeparatorText("PS2 path resolver");
        ImGui::Text("initialized=%u cwdDevice=%s", pathsInitialized ? 1u : 0u, cwdDevice.c_str());
        textPath("host base", hostBase);
        textPath("cdrom base", cdromBase);
        textPath("host cwd", hostCwd);
        textPath("cdrom cwd", cdromCwd);

        struct FdRow
        {
            int fd = 0;
            std::string device;
            std::string path;
        };

        std::vector<FdRow> fds;
        for (const PS2VfsDescriptorInfo &descriptor : runtime.vfs().descriptors())
        {
            fds.push_back({descriptor.descriptor, descriptor.device, descriptor.path});
        }
        std::sort(fds.begin(), fds.end(), [](const FdRow &a, const FdRow &b)
                  { return a.fd < b.fd; });

        ImGui::SeparatorText("FileIO descriptors");
        ImGui::Text("Open VFS descriptors: %zu", fds.size());
        if (ImGui::BeginTable("fileio_fds", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable, ImVec2(0, 90)))
        {
            ImGui::TableSetupColumn("FD");
            ImGui::TableSetupColumn("Device");
            ImGui::TableSetupColumn("Path");
            ImGui::TableHeadersRow();
            for (const FdRow &row : fds)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.fd);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.device.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.path.c_str());
            }
            ImGui::EndTable();
        }

        const ps2_stubs::CdDebugSnapshot cd = ps2_stubs::getCdDebugSnapshot();
        ImGui::SeparatorText("CDVD / sceCd state");
        ImGui::Text("initialized=%u lastError=%d mode=0x%08X streamingLbn=0x%08X endLbn=0x%08X nextPseudoLbn=0x%08X",
                    cd.initialized ? 1u : 0u,
                    cd.lastError,
                    cd.mode,
                    cd.streamingLbn,
                    cd.streamingEndLbn,
                    cd.nextPseudoLbn);
        ImGui::Text("imageValid=%u imageSize=%llu leafIndexBuilt=%u leafIndex=%zu looseIndex=%zu registeredFiles=%zu",
                    cd.imageSizeValid ? 1u : 0u,
                    static_cast<unsigned long long>(cd.imageSizeBytes),
                    cd.leafIndexBuilt ? 1u : 0u,
                    cd.leafIndexCount,
                    cd.loosePathIndexCount,
                    cd.files.size());
        textPath("CD resolved root", cd.cdRoot);
        textPath("CD image path", cd.cdImage);
        textPath("CD image size path", cd.imageSizePath);
        textPath("CD leaf index root", cd.leafIndexRoot);

        if (ImGui::BeginTable("cd_files", 6, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 180)))
        {
            ImGui::TableSetupColumn("Key");
            ImGui::TableSetupColumn("Base LBN");
            ImGui::TableSetupColumn("End LBN");
            ImGui::TableSetupColumn("Sectors");
            ImGui::TableSetupColumn("Bytes");
            ImGui::TableSetupColumn("Host path");
            ImGui::TableHeadersRow();
            for (const ps2_stubs::CdDebugFileEntry &row : cd.files)
            {
                const uint32_t endLbn = row.baseLbn + row.sectors;
                const std::string hostPath = pathToString(row.hostPath);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.key.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.baseLbn);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", endLbn);
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.sectors);
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.sizeBytes);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(hostPath.c_str());
            }
            ImGui::EndTable();
        }

        const ps2_stubs::MemoryCardDebugSnapshot mc = ps2_stubs::getMemoryCardDebugSnapshot();
        ImGui::SeparatorText("Memory card state");
        ImGui::Text("lastCmd=0x%X lastResult=%d nextFd=%d cvCursor=%d openFiles=%zu",
                    mc.lastCmd,
                    mc.lastResult,
                    mc.nextFd,
                    mc.cvFileCursor,
                    mc.openFiles.size());

        if (ImGui::BeginTable("mc_ports", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
        {
            ImGui::TableSetupColumn("Port");
            ImGui::TableSetupColumn("Formatted");
            ImGui::TableSetupColumn("Current dir");
            ImGui::TableSetupColumn("Host root");
            ImGui::TableHeadersRow();
            for (const ps2_stubs::MemoryCardDebugPort &port : mc.ports)
            {
                const std::string root = pathToString(port.rootPath);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", port.port);
                ImGui::TableNextColumn();
                ImGui::Text("%u", port.formatted ? 1u : 0u);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(port.currentDir.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(root.c_str());
            }
            ImGui::EndTable();
        }

        if (ImGui::BeginTable("mc_open_files", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 120)))
        {
            ImGui::TableSetupColumn("FD");
            ImGui::TableSetupColumn("Port");
            ImGui::TableSetupColumn("Host path");
            ImGui::TableHeadersRow();
            for (const ps2_stubs::MemoryCardDebugOpenFile &row : mc.openFiles)
            {
                const std::string path = pathToString(row.hostPath);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.fd);
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.port);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(path.c_str());
            }
            ImGui::EndTable();
        }
    }

    void drawIoTab(PS2Runtime &runtime)
    {
        PS2Memory &mem = runtime.memory();
        ImGui::SeparatorText("DMA/VIF/GIF IO registers");
        struct RegRow
        {
            const char *name;
            uint32_t addr;
        };
        static constexpr RegRow rows[] = {
            {"D_STAT", 0x1000e010u},
            {"VIF0_STAT", 0x10003800u},
            {"VIF0_FBRST", 0x10003810u},
            {"VIF0_ERR", 0x10003830u},
            {"VIF1_STAT", 0x10003c00u},
            {"VIF1_FBRST", 0x10003c10u},
            {"VIF1_ERR", 0x10003c30u},
            {"VIF0_CHCR", 0x10008000u},
            {"VIF0_MADR", 0x10008010u},
            {"VIF0_QWC", 0x10008020u},
            {"VIF0_TADR", 0x10008030u},
            {"VIF1_CHCR", 0x10009000u},
            {"VIF1_MADR", 0x10009010u},
            {"VIF1_QWC", 0x10009020u},
            {"VIF1_TADR", 0x10009030u},
            {"GIF_CHCR", 0x1000a000u},
            {"GIF_MADR", 0x1000a010u},
            {"GIF_QWC", 0x1000a020u},
            {"GIF_TADR", 0x1000a030u},
            {"IPU_FROM_CHCR", 0x1000b000u},
            {"IPU_TO_CHCR", 0x1000b400u},
        };

        if (ImGui::BeginTable("ioregs", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
        {
            ImGui::TableSetupColumn("Name");
            ImGui::TableSetupColumn("Addr");
            ImGui::TableSetupColumn("Value");
            ImGui::TableHeadersRow();
            for (const auto &row : rows)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.name);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.addr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", mem.readIORegister(row.addr));
            }
            ImGui::EndTable();
        }
    }

    bool writeRuntimeLogDump(const std::filesystem::path &path,
                             const std::vector<ps2_log::RuntimeLogEntry> &entries,
                             ImGuiTextFilter *filter,
                             std::string &error)
    {
        try
        {
            std::ofstream out(path, std::ios::out | std::ios::trunc);
            if (!out.is_open())
            {
                error = "failed to open dump path";
                return false;
            }

            out << "PS2 runtime log dump\n";
            out << "entries=" << entries.size() << "\n";
            out << "filter=" << (filter && filter->IsActive() ? filter->InputBuf : "<none>") << "\n";
            out << "ps2_log_txt=" << ps2_log::log_path() << "\n";
            out << "\n";
            out << "seq\ttext\n";

            for (const ps2_log::RuntimeLogEntry &entry : entries)
            {
                if (filter && filter->IsActive() && !filter->PassFilter(entry.text.c_str()))
                {
                    continue;
                }
                out << entry.seq << '\t' << entry.text;
                if (entry.text.empty() || entry.text.back() != '\n')
                {
                    out << '\n';
                }
            }
            return true;
        }
        catch (const std::exception &e)
        {
            error = e.what();
            return false;
        }
    }

    void drawLogsTab()
    {
        static ImGuiTextFilter s_logFilter;
        static bool s_autoScroll = true;
        static bool s_wrapText = false;
        static bool s_latestFirst = false;
        static std::string s_lastLogDumpPath;
        static std::string s_lastLogDumpError;

        bool paused = ps2_log::is_runtime_log_paused();
        std::vector<ps2_log::RuntimeLogEntry> entries = ps2_log::snapshot_runtime_log_entries();

        ImGui::SeparatorText("Runtime log ring buffer");
        ImGui::Text("Entries: %zu / %zu%s", entries.size(), ps2_log::kMaxRuntimeLogEntries, paused ? " (paused)" : "");
        ImGui::TextDisabled("Captures RUNTIME_LOG(...) calls. Direct std::cerr/std::cout writes are still console-only unless routed through RUNTIME_LOG.");
        ImGui::TextDisabled("Aggressive call trace file: %s", ps2_log::log_path().c_str());

        if (ImGui::Button("Clear logs"))
        {
            ps2_log::clear_runtime_log_entries();
            entries.clear();
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Pause capture", &paused))
        {
            ps2_log::set_runtime_log_paused(paused);
        }
        ImGui::SameLine();
        ImGui::Checkbox("Auto-scroll", &s_autoScroll);
        ImGui::SameLine();
        ImGui::Checkbox("Wrap", &s_wrapText);
        ImGui::SameLine();
        ImGui::Checkbox("Latest first", &s_latestFirst);

        s_logFilter.Draw("Filter", 260.0f);
        ImGui::SameLine();
        if (ImGui::Button("Copy visible"))
        {
            std::ostringstream out;
            auto appendEntry = [&](const ps2_log::RuntimeLogEntry &entry)
            {
                if (s_logFilter.IsActive() && !s_logFilter.PassFilter(entry.text.c_str()))
                {
                    return;
                }
                out << entry.seq << '\t' << entry.text;
                if (entry.text.empty() || entry.text.back() != '\n')
                {
                    out << '\n';
                }
            };

            if (s_latestFirst)
            {
                for (auto it = entries.rbegin(); it != entries.rend(); ++it)
                {
                    appendEntry(*it);
                }
            }
            else
            {
                for (const ps2_log::RuntimeLogEntry &entry : entries)
                {
                    appendEntry(entry);
                }
            }
            const std::string text = out.str();
            ImGui::SetClipboardText(text.c_str());
        }
        ImGui::SameLine();
        if (ImGui::Button("Dump logs TXT"))
        {
            s_lastLogDumpError.clear();
            const std::filesystem::path dumpPath = makeDebugDumpPath("runtime_log", 0u);
            if (writeRuntimeLogDump(dumpPath, entries, &s_logFilter, s_lastLogDumpError))
            {
                s_lastLogDumpPath = dumpPath.string();
                ImGui::SetClipboardText(s_lastLogDumpPath.c_str());
            }
            else
            {
                s_lastLogDumpPath.clear();
            }
        }

        if (!s_lastLogDumpPath.empty())
        {
            ImGui::TextDisabled("Last dump: %s", s_lastLogDumpPath.c_str());
        }
        if (!s_lastLogDumpError.empty())
        {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "Dump failed: %s", s_lastLogDumpError.c_str());
        }

        ImGui::Separator();
        const ImGuiTableFlags tableFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX;
        if (ImGui::BeginTable("runtime_logs", 2, tableFlags, ImVec2(0, 430)))
        {
            ImGui::TableSetupColumn("Seq", ImGuiTableColumnFlags_WidthFixed, 80.0f);
            ImGui::TableSetupColumn("Text", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();

            auto drawEntry = [&](const ps2_log::RuntimeLogEntry &entry)
            {
                if (s_logFilter.IsActive() && !s_logFilter.PassFilter(entry.text.c_str()))
                {
                    return;
                }

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(entry.seq));
                ImGui::TableNextColumn();
                if (s_wrapText)
                {
                    ImGui::TextWrapped("%s", entry.text.c_str());
                }
                else
                {
                    ImGui::TextUnformatted(entry.text.c_str());
                }
            };

            if (s_latestFirst)
            {
                for (auto it = entries.rbegin(); it != entries.rend(); ++it)
                {
                    drawEntry(*it);
                }
            }
            else
            {
                for (const ps2_log::RuntimeLogEntry &entry : entries)
                {
                    drawEntry(entry);
                }
            }

            if (s_autoScroll && !s_latestFirst && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4.0f)
            {
                ImGui::SetScrollHereY(1.0f);
            }
            ImGui::EndTable();
        }
    }

#endif
}
void PS2DebugPanel::initialize()
{
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    if (!m_initialized)
    {
        rlImGuiSetup(true);
        ps2menu::initialize();
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad; // menus work with a controller
        // ...the one the game uses; none while a button is being chosen.
        g_ps2xImGuiPadSelector = []() { return g_padCapture ? 99 : ps2ActiveGamepad(); };
        m_initialized = true;
        ps2AchievementsPanelDrawsPopups();
    }
#endif
}

void PS2DebugPanel::shutdown()
{
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    if (m_initialized)
    {
        ps2menu::shutdown();
        rlImGuiShutdown();
        m_initialized = false;
    }
#endif
}

namespace
{
    // Input-device prompts: the runtime's own hints and overlay text name the
    // buttons of the active device (Xbox / Steam / PlayStation pads, or the
    // keyboard). Detected from the gamepad's reported name.
    enum class InputDeviceKind
    {
        Keyboard,
        Xbox,
        Steam,
        DualSense,
        DualShock,
        Switch,
        Generic
    };

    InputDeviceKind activeInputDevice()
    {
        switch (ps2InputDeviceKind())
        {
            case PS2InputDevice::Keyboard: return InputDeviceKind::Keyboard;
            case PS2InputDevice::Xbox: return InputDeviceKind::Xbox;
            case PS2InputDevice::Steam: return InputDeviceKind::Steam;
            case PS2InputDevice::DualSense: return InputDeviceKind::DualSense;
            case PS2InputDevice::DualShock: return InputDeviceKind::DualShock;
            case PS2InputDevice::Switch: return InputDeviceKind::Switch;
            default: return InputDeviceKind::Generic;
        }
    }

    const char *inputDeviceName(InputDeviceKind kind)
    {
        switch (kind)
        {
            case InputDeviceKind::Keyboard: return "keyboard";
            case InputDeviceKind::Xbox: return "Xbox controller";
            case InputDeviceKind::Steam: return "Steam controller";
            case InputDeviceKind::DualSense: return "DualSense controller";
            case InputDeviceKind::DualShock: return "DualShock 4 controller";
            case InputDeviceKind::Switch: return "Switch controller";
            default: return "gamepad";
        }
    }

    // The face button that goes back in menus ("Circle" on a PlayStation pad,
    // "B" on Xbox/Steam/generic pads, no button on the keyboard).
    const char *backButtonName(InputDeviceKind kind)
    {
        switch (kind)
        {
            case InputDeviceKind::DualSense:
            case InputDeviceKind::DualShock:
                return "Circle";
            case InputDeviceKind::Keyboard:
                return nullptr;
            default:
                return "B"; // Xbox / Steam / Switch / generic pads
        }
    }

    // How to skip music-folder tracks on the active device.
    const char *trackSkipPrompt(InputDeviceKind kind)
    {
        switch (kind)
        {
            case InputDeviceKind::Keyboard: return "F10 skips a track";
            default: return "D-pad Right / Left skip tracks";
        }
    }

    // The pictures of the prompt set in use, drawn like the ones the game gets
    // (ps2_prompt_art) and made again when the set or a key changes. For a
    // controller: one per host button; for the keyboard: the keys below.
    constexpr int kPreviewActions[] = {ps2controls::Sprint, ps2controls::Jump, ps2controls::Fire, ps2controls::Aim,
                                       ps2controls::Interact, ps2controls::EnterVehicle, ps2controls::Handbrake,
                                       ps2controls::Pause, ps2controls::MenuAccept, ps2controls::MenuBack};
    std::vector<Texture2D> g_promptPreview;
    bool g_promptPreviewIsPad = false;

    void refreshPromptPreview()
    {
        static std::string s_made = "-";
        const std::string set = ps2CurrentPromptSet();
        const bool keyboard = set == "keyboard";
        std::string wanted = set;
        if (keyboard)
            for (const int action : kPreviewActions)
                for (const int key : ps2HostSettings().keys[action])
                    wanted += "," + std::to_string(key);
        if (wanted == s_made)
            return;
        s_made = wanted;
        for (Texture2D &t : g_promptPreview)
            UnloadTexture(t);
        g_promptPreview.clear();
        g_promptPreviewIsPad = !keyboard;
        constexpr int kSize = 128;
        const int count = keyboard ? static_cast<int>(std::size(kPreviewActions)) : static_cast<int>(ps2controls::kHostButtonCount);
        for (int i = 0; i < count && !set.empty(); ++i)
        {
            std::vector<unsigned char> rgba = ps2PromptArtPreview(set, keyboard ? kPreviewActions[i] : i, kSize);
            if (rgba.size() != static_cast<size_t>(kSize) * kSize * 4u)
                break;
            Image img{rgba.data(), kSize, kSize, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            Texture2D tex = LoadTextureFromImage(img);
            GenTextureMipmaps(&tex);
            SetTextureFilter(tex, TEXTURE_FILTER_TRILINEAR);
            g_promptPreview.push_back(tex);
        }
    }

    void promptPreviewImage(int i, float size)
    {
        ImGui::Image(static_cast<ImTextureID>(static_cast<uint64_t>(g_promptPreview[i].id)), ImVec2(size, size));
    }

    // The host buttons that reach `ps2Button`, the first two of them.
    void padActionButtons(const int (&map)[ps2controls::kHostButtonCount], int ps2Button, int (&bound)[2])
    {
        bound[0] = bound[1] = ps2controls::kNone;
        int found = 0;
        for (int b = 0; b < ps2controls::kHostButtonCount && found < 2; ++b)
            if (map[b] == ps2Button)
                bound[found++] = b;
    }

    // A controller button by the name on that controller.
    const char *padButtonLabel(int button)
    {
        static const char *kPlayStation[ps2controls::kHostButtonCount] = {
            "Cross", "Circle", "Square", "Triangle", "L1", "R1", "L2", "R2", "L3 (left stick)", "R3 (right stick)",
            "Create / Share", "Options", "D-pad up", "D-pad down", "D-pad left", "D-pad right"};
        const InputDeviceKind device = activeInputDevice();
        const std::string set = ps2CurrentPromptSet();
        // The Steam Controller and Steam Deck name these as PlayStation does.
        if ((device == InputDeviceKind::Steam || set == "steam") && button >= ps2controls::PadLB && button <= ps2controls::PadRS)
            return kPlayStation[button];
        const bool playStation = device == InputDeviceKind::DualSense || device == InputDeviceKind::DualShock || set == "dualsense" ||
                                 set == "dualshock";
        return playStation ? kPlayStation[button] : ps2controls::hostButtonName(button);
    }

    void drawPromptSetPreview()
    {
        refreshPromptPreview();
        if (g_promptPreview.empty())
            return;
        const float size = std::round(30.0f * std::max(1.0f, static_cast<float>(GetScreenHeight()) / 720.0f));
        ImGui::Spacing();
        const int shown = std::min(static_cast<int>(g_promptPreview.size()), static_cast<int>(ps2controls::PadUp));
        for (int i = 0; i < shown; ++i)
        {
            if (i > 0)
                ImGui::SameLine(0.0f, 6.0f);
            promptPreviewImage(i, size);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", g_promptPreviewIsPad ? padButtonLabel(i)
                                                             : ps2controls::actionName(kPreviewActions[i]));
        }
        ImGui::Spacing();
    }

    // Every crosshair in its real size, the chosen one framed, the others fainter.
    bool drawCrosshairPreview(int &chosen, float size)
    {
        struct
        {
            ImDrawList *draw;
            float alpha;
            ImU32 shade(bool outline) const { return ImGui::GetColorU32(outline ? ImVec4(0, 0, 0, 0.6f * alpha) : ImVec4(1, 1, 1, 0.92f * alpha)); }
            void disc(float x, float y, float r, bool outline) { draw->AddCircleFilled(ImVec2(x, y), r, shade(outline)); }
            void rect(float x0, float y0, float x1, float y1, bool outline) { draw->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), shade(outline)); }
            void line(float x0, float y0, float x1, float y1, float w, bool outline)
            {
                draw->PathLineTo(ImVec2(x0, y0)); // (AddLine would shift it by half a pixel)
                draw->PathLineTo(ImVec2(x1, y1));
                draw->PathStroke(shade(outline), 0, w);
            }
            void ring(float x, float y, float inner, float outer, float from, float to, bool outline)
            {
                const bool whole = to - from >= 360.0f;
                draw->PathArcTo(ImVec2(x, y), (inner + outer) * 0.5f, from * DEG2RAD, to * DEG2RAD, whole ? 72 : 24);
                if (whole)
                    draw->_Path.pop_back(); // closed below
                draw->PathStroke(shade(outline), whole ? ImDrawFlags_Closed : 0, outer - inner);
            }
        } canvas{ImGui::GetWindowDrawList(), 1.0f};
        const float unit = std::max(1.0f, static_cast<float>(GetScreenHeight()) / 480.0f);
        const float cell = std::round(std::max(30.0f, 26.0f * size) * unit);
        const int before = chosen;
        const int perRow = std::max(1, static_cast<int>((ImGui::GetContentRegionAvail().x + 4.0f) / (cell + 4.0f)));
        for (int i = 0; i < kPs2CrosshairCount; ++i)
        {
            if (i % perRow != 0)
                ImGui::SameLine(0.0f, 4.0f);
            const ImVec2 at = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(cell, cell));
            const bool hovered = ImGui::IsItemHovered();
            if (hovered)
                ImGui::SetTooltip("%s", kPs2Crosshairs[i]);
            if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                chosen = i;
            if (chosen == i && i != before)
                ps2menu::sound(ps2menu::Cue::Select);
            // On a dark tile: the menu of VCS is light.
            const ImVec2 end(at.x + cell, at.y + cell);
            canvas.draw->AddRectFilled(at, end, IM_COL32(40, 44, 52, 235), 2.0f * unit);
            if (i == before)
                canvas.draw->AddRect(at, end, ImGui::GetColorU32(ImGuiCol_CheckMark), 2.0f * unit, 0, 1.5f * unit);
            canvas.alpha = i == before || hovered ? 1.0f : 0.6f;
            ps2DrawCrosshair(canvas, i, at.x + cell * 0.5f, at.y + cell * 0.5f, unit * size);
        }
        return chosen != before;
    }
}

void PS2DebugPanel::draw(PS2Runtime &runtime)
{
    ps2LogSetRuntime(&runtime); // for the freeze watchdog and debug reports
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    if (!m_initialized)
    {
        return;
    }

    if (IsKeyPressed(KEY_F1))
    {
        toggleVisible();
    }
    static bool s_openAtStart = std::getenv("PS2X_OPEN_SETTINGS") != nullptr; // UI checks
    if (std::exchange(s_openAtStart, false))
        g_ps2SettingsMenuOpen.store(true, std::memory_order_relaxed);

    // Where the settings are, for the first seconds of a run.
    const bool showHint = ps2HostSettings().startupHint && GetTime() < 10.0;
    const bool settingsOpen = g_ps2SettingsMenuOpen.load(std::memory_order_relaxed);
    // Typed cheat words, while the game has the keyboard (before ImGui takes
    // the typed characters for the frame).
    if (!settingsOpen && !m_visible && ps2HostSettings().typedCheats)
        ps2CheatsTypedKeys();
    // Music folder station: the track title for a few seconds when it starts.
    double trackStarted = 0.0;
    const std::string track = ps2MusicStationNowPlaying(trackStarted);
    const bool showTrack = !track.empty() && GetTime() - trackStarted < 4.0;
    if (!settingsOpen)
        m_menuShown = false; // opens at its first page again
    const std::vector<Ps2AchievementPopup> popups = ps2AchievementsPopups();
    static bool s_drewLastFrame = false;
    if (!m_visible && !settingsOpen && !showHint && !showTrack && popups.empty())
    {
        s_drewLastFrame = false;
        return;
    }
    // Keys and buttons are only passed on while something is drawn. Those let go
    // in between would count as held: the Esc that closed the menu then also
    // answered the next question with "Cancel", as soon as it opened.
    if (!std::exchange(s_drewLastFrame, true))
    {
        ImGui::GetIO().ClearInputKeys();
        ImGui::GetIO().ClearInputMouse();
    }

    // The runtime draws the settings menu's cursor.
    if (settingsOpen)
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    else
        ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    if (settingsOpen)
        ps2menu::feedStick(g_padCapture ? -1 : ps2ActiveGamepad());
    rlImGuiBegin();
    if (settingsOpen)
        drawSettingsMenu(runtime);
    else if (showHint)
        drawSettingsHint();
    if (showTrack && !settingsOpen)
    {
        const float scale = std::max(1.0f, static_cast<float>(GetScreenHeight()) / 720.0f);
        ImGui::SetNextWindowPos(ImVec2(static_cast<float>(GetScreenWidth()) - 16.0f * scale, 16.0f * scale), ImGuiCond_Always,
                                ImVec2(1.0f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.55f);
        if (ImGui::Begin("##now-playing", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav))
        {
            ImGui::PushFont(ps2menu::textFont(), std::round(14.0f * scale));
            ImGui::Text("%s", ps2MusicStationName());
            ImGui::TextDisabled("%s", track.c_str());
            ImGui::TextDisabled("%s", trackSkipPrompt(activeInputDevice()));
            ImGui::PopFont();
        }
        ImGui::End();
    }
    if (m_visible)
        drawDebugger(runtime);
    for (size_t i = 0; i < popups.size(); ++i)
    {
        const Ps2AchievementPopup &popup = popups[i];
        ps2menu::achievementPopup(static_cast<int>(i), popup.title.c_str(), popup.description.c_str(), popup.picture.c_str(),
                                  popup.points, popup.age, kPs2AchievementPopupSeconds);
    }
    rlImGuiEnd();
#else
    (void)runtime;
#endif
}

void PS2DebugPanel::drawDebugger(PS2Runtime &runtime)
{
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    ImGui::SetNextWindowSize(ImVec2(780.0f, 620.0f), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Runtime Debugger", &m_visible, ImGuiWindowFlags_MenuBar))
    {
        if (ImGui::BeginMenuBar())
        {
            ImGui::MenuItem("Registers", nullptr, &m_showRegisters);
            ImGui::EndMenuBar();
        }

        if (ImGui::BeginTabBar("debug-tabs"))
        {
            if (ImGui::BeginTabItem("CPU"))
            {
                drawCpuTab(runtime, m_showRegisters);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Threads"))
            {
                drawThreadsTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Kernel"))
            {
                drawKernelTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("IOP/SIF"))
            {
                drawIopTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("RPC History"))
            {
                drawRpcHistoryTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("PAD"))
            {
                drawPadTab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("File/CD"))
            {
                drawFileCdTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("GS"))
            {
                drawGsTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("DMA/IO"))
            {
                drawIoTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Logs"))
            {
                drawLogsTab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Memory"))
            {
                uint32_t bytes = m_memoryBytes;
                ImGui::InputScalar("Address", ImGuiDataType_U32, &m_memoryAddress, nullptr, nullptr, "%08X", ImGuiInputTextFlags_CharsHexadecimal);
                ImGui::InputScalar("Bytes", ImGuiDataType_U32, &bytes, nullptr, nullptr, "%u");
                m_memoryBytes = std::clamp<unsigned int>(bytes, 16u, 0x1000u);
                ImGui::SameLine();
                if (ImGui::Button("PC"))
                    m_memoryAddress = runtime.m_debugPc.load(std::memory_order_relaxed);
                ImGui::SameLine();
                if (ImGui::Button("SP"))
                    m_memoryAddress = runtime.m_debugSp.load(std::memory_order_relaxed);
                ImGui::SameLine();
                if (ImGui::Button("GP"))
                    m_memoryAddress = runtime.m_debugGp.load(std::memory_order_relaxed);
                ImGui::Separator();
                drawHexDump(runtime.memory().getRDRAM(), m_memoryAddress, m_memoryBytes);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::End();
#else
    (void)runtime;
#endif
}

void PS2DebugPanel::drawSettingsHint()
{
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    const float scale = std::max(1.0f, static_cast<float>(GetScreenHeight()) / 720.0f);
    ImGui::SetNextWindowPos(ImVec2(12.0f * scale, static_cast<float>(GetScreenHeight()) - 12.0f * scale), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.55f);
    if (ImGui::Begin("##settings-hint", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav))
    {
        ImGui::PushFont(ps2menu::textFont(), std::round(14.0f * scale));
        ImGui::TextUnformatted("Settings: pause menu > Display and PC > PC Options");
        ImGui::PopFont();
    }
    ImGui::End();
#endif
}

// The value search, above the address watcher: search, narrow, then watch the one
// that is left. This is the half of authoring a condition that the watcher cannot
// do - the watcher answers "what is at this address", and this answers "where is
// this value".
static void drawMemorySearch(const uint8_t *rdram)
{
    static MemorySearch search;

    ImGui::TextUnformatted("Memory search");
    ImGui::TextWrapped("Find a number you can see in the game, then narrow it by what it does - do the thing in the "
                       "game between presses. Most counters are not on screen at all: search for what you can see, "
                       "or narrow by Changed after doing the thing.");

    ImGui::SetNextItemWidth(150.0f);
    ImGui::InputText("value", search.valueText, sizeof search.valueText);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f);
    const char *widths[] = {"byte", "16-bit", "32-bit", "float"};
    ImGui::Combo("as", &search.width, widths, 4);
    ImGui::SameLine();
    if (ImGui::Button("Search"))
        searchFor(rdram, search);

    if (!search.candidates.empty())
    {
        ImGui::SameLine();
        if (ImGui::Button("Changed"))
            narrow(rdram, search, Narrow::Changed);
        ImGui::SameLine();
        if (ImGui::Button("Unchanged"))
            narrow(rdram, search, Narrow::Unchanged);
        ImGui::SameLine();
        if (ImGui::Button("Increased"))
            narrow(rdram, search, Narrow::Increased);
        ImGui::SameLine();
        if (ImGui::Button("Decreased"))
            narrow(rdram, search, Narrow::Decreased);
        ImGui::SameLine();
        if (ImGui::Button("Clear"))
        {
            search.candidates.clear();
            search.previous.clear();
            search.note.clear();
        }
    }
    if (!search.note.empty())
        ImGui::TextDisabled("%s", search.note.c_str());

    if (!search.candidates.empty() &&
        ImGui::BeginTable("search-results", 3,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit |
                              ImGuiTableFlags_ScrollY,
                          ImVec2(0.0f, 200.0f)))
    {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("address");
        ImGui::TableSetupColumn("now");
        ImGui::TableSetupColumn("was");
        ImGui::TableHeadersRow();
        const size_t shown = search.candidates.size() < 256 ? search.candidates.size() : 256;
        for (size_t i = 0; i < shown; ++i)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("0x%08X", search.candidates[i]);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(formatValue(readAs(rdram, search.candidates[i], search.width), search.width).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(formatValue(search.previous[i], search.width).c_str());
        }
        ImGui::EndTable();
    }
}

// --------------------------------------------------------------- achievements
// The list, and the tool used to author the next one. A set is worth nothing
// until its addresses are right, and watching a candidate address while playing
// is how a condition gets confirmed - so the watcher lives here rather than in a
// separate build. See docs/vcs-handoff.md for the set's design and the addresses
// still to be hunted.
static void drawAddressTools(PS2Runtime &runtime)
{
    const uint8_t *searchRam = runtime.memory().getRDRAM();
    if (searchRam != nullptr)
        drawMemorySearch(searchRam);

    ImGui::Separator();
    ImGui::TextUnformatted("Address watcher");
    ImGui::TextWrapped("Guest addresses in hex, separated by anything. Watch them while you play: this is how a "
                       "condition's address is found and confirmed.");
    static char addresses[256] = "";
    static std::vector<uint32_t> watched;
    if (ImGui::InputText("##watched-addresses", addresses, sizeof addresses))
    {
        watched.clear();
        uint32_t value = 0;
        bool inNumber = false;
        for (const char *p = addresses;; ++p)
        {
            const char c = *p;
            const int digit = (c >= '0' && c <= '9')   ? c - '0'
                              : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                              : (c >= 'A' && c <= 'F') ? c - 'A' + 10
                                                       : -1;
            if (digit >= 0)
            {
                value = (value << 4) | static_cast<uint32_t>(digit);
                inNumber = true;
            }
            else
            {
                if (inNumber)
                    watched.push_back(value);
                value = 0;
                inNumber = false;
                if (c == '\0')
                    break;
            }
        }
    }
    const uint8_t *rdram = runtime.memory().getRDRAM();
    if (!watched.empty() && rdram != nullptr &&
        ImGui::BeginTable("watched", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit))
    {
        ImGui::TableSetupColumn("address");
        ImGui::TableSetupColumn("u8");
        ImGui::TableSetupColumn("u16");
        ImGui::TableSetupColumn("u32");
        ImGui::TableSetupColumn("f32");
        ImGui::TableHeadersRow();
        for (const uint32_t address : watched)
        {
            const size_t at = address & PS2_RAM_MASK;
            uint8_t asByte = 0;
            uint16_t asHalf = 0;
            uint32_t asWord = 0;
            float asFloat = 0.0f;
            std::memcpy(&asByte, rdram + at, 1);
            std::memcpy(&asHalf, rdram + (at & ~size_t(1)), 2);
            std::memcpy(&asWord, rdram + (at & ~size_t(3)), 4);
            std::memcpy(&asFloat, rdram + (at & ~size_t(3)), 4);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("0x%08X", address);
            ImGui::TableNextColumn();
            ImGui::Text("%u", asByte);
            ImGui::TableNextColumn();
            ImGui::Text("%u", asHalf);
            ImGui::TableNextColumn();
            ImGui::Text("%u", asWord);
            ImGui::TableNextColumn();
            ImGui::Text("%.3f", asFloat);
        }
        ImGui::EndTable();
    }
}

#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
// ------------------------------------------------------------ the settings menu
// The look (rows, tabs, the list at the left) is ps2_menu_style.cpp; here are
// the settings. Every page returns true when a setting was changed.
namespace menu = ps2menu;

bool PS2DebugPanel::drawDisplayPage()
{
    PS2HostSettings &settings = ps2HostSettings();
    bool changed = false;

    static const char *kModes[] = {"Windowed", "Borderless fullscreen", "Fullscreen"};
    int mode = static_cast<int>(settings.displayMode);
    if (menu::choice("Display mode", &mode, kModes, IM_ARRAYSIZE(kModes)))
    {
        settings.displayMode = static_cast<PS2HostSettings::DisplayMode>(mode);
        ps2HostSettingsRequestWindowApply();
        changed = true;
    }
    if (settings.displayMode == PS2HostSettings::DisplayMode::Windowed)
    {
        struct Size
        {
            int w, h;
        };
        static const Size kSizes[] = {{640, 480}, {960, 720}, {1280, 960}, {1440, 1080}, {1280, 720},
                                      {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
        char current[32];
        std::snprintf(current, sizeof(current), "%d x %d", settings.windowWidth, settings.windowHeight);
        if (menu::beginList("Window size", current))
        {
            const int monitor = GetCurrentMonitor();
            for (const Size &size : kSizes)
            {
                if (size.w > GetMonitorWidth(monitor) || size.h > GetMonitorHeight(monitor))
                    continue;
                char label[32];
                std::snprintf(label, sizeof(label), "%d x %d", size.w, size.h);
                if (ImGui::Selectable(label, size.w == settings.windowWidth && size.h == settings.windowHeight))
                {
                    settings.windowWidth = size.w;
                    settings.windowHeight = size.h;
                    ps2HostSettingsRequestWindowApply();
                    changed = true;
                }
            }
            menu::endList();
        }
    }

    static const char *kAspects[] = {"4:3 (original)", "16:9", "Stretch"};
    int aspect = static_cast<int>(settings.aspect);
    if (menu::choice("Aspect ratio", &aspect, kAspects, IM_ARRAYSIZE(kAspects)))
    {
        settings.aspect = static_cast<PS2HostSettings::Aspect>(aspect);
        changed = true;
    }
    menu::help(settings.aspect == PS2HostSettings::Aspect::Widescreen
                   ? "The game's own Widescreen option is switched on automatically."
                   : "The game's own Widescreen option is switched off automatically.");
    if (settings.aspect != PS2HostSettings::Aspect::Standard)
    {
        changed |= menu::toggle("Keep opening videos in 4:3", &settings.videosKeepShape);
        menu::help("The logos and opening credits were made for 4:3 screens. On: shown in their own shape with black "
                   "bars at the sides. Off: stretched to fill the picture.");
    }

    // VSync: the swap waits for the display. Off, the port only had
    // SetTargetFPS(60) - a software cap, not a sync - which is what tore. On is
    // also what a VRR display needs.
    changed |= menu::toggle("VSync", &settings.vsync);
    menu::help("Waits for the display, so no picture is torn. Needed for FreeSync and G-Sync.");
    changed |= menu::toggle("Lock to display refresh", &settings.displaySync);
    menu::help("With VSync on and a 60, 120, 180 or 240 Hz display: the game runs in step with the screen, so every "
               "picture is shown equally long (no once-a-second judder).");
    changed |= menu::toggle("Frame pacing (experimental)", &settings.presentPacing);
    menu::help("Evens out how long each picture stays on screen. Can cause jitter on high refresh rate displays "
               "(120 Hz and above).");

    menu::section("Motion");
    extern std::atomic<bool> g_ps2Fps60Available; // game_overrides.cpp
    if (g_ps2Fps60Available.load(std::memory_order_relaxed))
    {
        changed |= menu::toggle("60 FPS (experimental)", &settings.fps60);
        menu::help("The game draws 60 pictures a second instead of 30. Needs a fast PC: if the game fps drops below 60, "
                   "the whole game slows down.");
    }
    if (ps2HostSettingsGpuRenderer())
    {
        changed |= menu::toggle("Smooth motion (experimental)", &settings.smoothMotion);
        menu::help("Draws extra pictures between the game's own, as many as the display shows (120, 144, 180, 240 Hz). "
                   "Needs a fast PC and adds a very small delay. On a 60 Hz display it helps only with \"60 FPS\" off: the game "
                   "draws 30, and this makes 60 of them.");
        if (settings.smoothMotion)
        {
            const int refresh = GetMonitorRefreshRate(GetCurrentMonitor());
            const auto label = [&](int rate, char *text, size_t size)
            {
                if (rate == 0 || rate >= refresh)
                    std::snprintf(text, size, "As the display (%d)", refresh);
                else
                    std::snprintf(text, size, "%d%s", rate,
                                  SmoothMotionPlan::make(refresh, rate, true).cap ? " (FreeSync / G-Sync)" : "");
            };
            char text[64];
            label(settings.smoothMotionRate, text, sizeof(text));
            if (menu::beginList("Pictures per second", text))
            {
                std::vector<int> rates = {200, 180, 165, 144, 120, 100, 90, 75};
                for (int parts = 2; refresh / parts > 60; ++parts)
                    rates.push_back(refresh / parts);
                std::sort(rates.begin(), rates.end(), std::greater<int>());
                rates.erase(std::unique(rates.begin(), rates.end()), rates.end());
                rates.insert(rates.begin(), 0);
                for (const int rate : rates)
                {
                    if (rate >= refresh)
                        continue;
                    label(rate, text, sizeof(text));
                    if (ImGui::Selectable(text, rate == settings.smoothMotionRate))
                    {
                        settings.smoothMotionRate = rate;
                        changed = true;
                    }
                }
                menu::endList();
            }
            menu::help("How many pictures a second smooth motion makes, the game's own included.");
            if (settings.smoothMotionRate > 0 && settings.smoothMotionRate < refresh && settings.vsync &&
                SmoothMotionPlan::make(refresh, settings.smoothMotionRate, true).cap)
                menu::warn("%d does not go evenly into %d Hz: smooth only while FreeSync or G-Sync is working (usually in "
                           "full screen). Without it, movement will judder.",
                           settings.smoothMotionRate, refresh);
        }
    }

    menu::section("Performance display");
    changed |= menu::toggle("Performance display", &settings.showFps);
    menu::help("Lines of numbers in a corner while you play; choose which ones below.");
    if (settings.showFps)
    {
        int chosen = 0;
        for (const PS2PerfItemInfo &item : kPerfItems)
            chosen += (settings.perfItems & item.bit) != 0u ? 1 : 0;
        char preview[48];
        std::snprintf(preview, sizeof(preview), "%d of %d", chosen, static_cast<int>(std::size(kPerfItems)));
        if (menu::beginList("Choose stats", preview))
        {
            for (const PS2PerfItemInfo &item : kPerfItems)
            {
                bool on = (settings.perfItems & item.bit) != 0u;
                if (ImGui::Checkbox(item.label, &on))
                {
                    settings.perfItems ^= item.bit;
                    changed = true;
                }
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
                    ImGui::SetTooltip("%s", item.hint);
            }
            menu::endList();
        }
    }

    menu::section("This menu");
    changed |= menu::toggle("Show this menu every time the game starts", &settings.showAtLaunch);
    changed |= menu::toggle("Say where this menu is when the game starts", &settings.startupHint);
    menu::help("The line in the corner during the first ten seconds.");
    changed |= menu::toggle("Menu sounds", &settings.menuSounds);
    menu::help("The game's own menu sounds, read from your copy of the game.");
    if (menu::action("Open the menu art folder"))
        ps2OpenFolder(menu::artFolder());
    menu::help("Your own pictures for this menu go in that folder: logo.png (transparent, top left), character.png (transparent, on "
               "the first page) and background.png. All are optional; a note in the folder says more.");
    if (menu::action("Look for new menu pictures", menu::hasOwnLogo() && menu::hasCharacter() ? "logo, character"
                                                   : menu::hasOwnLogo()                       ? "logo"
                                                   : menu::hasCharacter()                     ? "character"
                                                                                              : "none yet"))
        menu::reloadArt();
    menu::help("Reads the folder again, after you put pictures in or took some out. At the right: what is in use now.");
    return changed;
}

bool PS2DebugPanel::drawGraphicsPage()
{
    PS2HostSettings &settings = ps2HostSettings();
    bool changed = false;
    const bool gpu = ps2HostSettingsGpuRenderer();
    const bool vulkan = g_gsVulkanActive.load(std::memory_order_relaxed);

    // The renderer is chosen at start (the GS backend is made once), so a change
    // here waits for the next launch.
    static const char *kRenderers[] = {"OpenGL", "CPU (exact, slow)", "Vulkan (experimental)"};
    int renderer = static_cast<int>(settings.renderer);
    if (menu::choice("Renderer", &renderer, kRenderers, IM_ARRAYSIZE(kRenderers)))
    {
        settings.renderer = static_cast<PS2HostSettings::Renderer>(renderer);
        changed = true;
    }
    menu::help("OpenGL draws the game on your graphics card: fast, upscaling, texture packs. CPU draws it on the processor, "
               "exactly as the PS2 did, but much slower and without upscaling or texture packs. Vulkan (experimental) has no "
               "smooth motion yet; if it cannot start, OpenGL is used. Applies the next time the game starts.");
    const PS2HostSettings::Renderer running = vulkan ? PS2HostSettings::Renderer::Vulkan
                                              : gpu  ? PS2HostSettings::Renderer::OpenGL
                                                     : PS2HostSettings::Renderer::Cpu;
    if (settings.renderer != running)
        menu::warn("Restart the game to switch renderer.");
    // Which renderer is actually running, and what it got. On Windows there is
    // no console to print it to, and the CPU rasterizer silently lacks texture
    // replacement and scaling.
    if (vulkan)
        menu::info("Running: Vulkan (%s)", g_gsVulkanInfo);
    else if (gpu)
        menu::info("Running: OpenGL (%s)", ps2HostSettingsGpuInfo().c_str());
    else
        menu::warn("Running: CPU rasterizer (no texture replacement, no internal resolution). If you did not choose it, the "
                   "GPU renderer could not start: see the log.");

    ImGui::BeginDisabled(!gpu && !vulkan);
    {
        // In display terms: the PS2 draws 448 lines, so each step is a multiple
        // of that. Auto picks from the window height.
        char automatic[64];
        const int scale = ps2HostSettingsEffectiveScale();
        if (settings.internalScale == 0)
            std::snprintf(automatic, sizeof(automatic), "Auto (now %dx, %d lines)", scale, 448 * scale);
        else
            std::snprintf(automatic, sizeof(automatic), "Auto (match my display)");
        const char *kInternal[] = {automatic, "1x - PS2, about 480p", "2x - about 900p", "3x - about 1350p", "4x - about 1800p"};
        int internal = std::clamp(settings.internalScale, 0, 4);
        if (menu::choice("Internal resolution", &internal, kInternal, IM_ARRAYSIZE(kInternal)))
        {
            settings.internalScale = internal;
            changed = true;
        }
        menu::help("Higher looks sharper but needs a faster graphics card. 3x is great for 1080p and 1440p displays, 4x for 4K.");
    }
    changed |= menu::toggle("Complete trees", &settings.fixTreeTransparency);
    menu::help("Off: the see-through parts of leaves cut pieces off the trees and the sky behind them. Slightly faster.");
    ImGui::EndDisabled();
    changed |= menu::toggle("Smooth scaling", &settings.smoothFiltering);
    menu::help("Softens the picture when it is stretched to the window. Off: hard pixels.");

    menu::section("View");
    // No FOV slider: the game has its own swappable FOVs (the in-game options),
    // and overriding them here only fought them.
    {
        static const char *kLevels[] = {"Adjustable", "Ultra", "High fidelity"};
        int level = settings.highFidelity ? 2 : settings.noPopIn ? 1 : 0;
        if (menu::choice("View distance", &level, kLevels, IM_ARRAYSIZE(kLevels)))
        {
            settings.noPopIn = level >= 1;
            settings.highFidelity = level == 2;
            changed = true;
        }
        // What each was tuned on, for 60 pictures a second at 1440p.
        static constexpr const char *kAbout[] = {
            "For any PC: start with a draw distance of 1x and raise it while the game stays smooth.",
            "Everything is drawn as far away as the game can manage, cars and pedestrians included, with much less popping "
            "up. Tuned for GeForce RTX 2070 Super class graphics and a fast CPU (1440p, 4x resolution). On less, lower the "
            "resolution first.",
            "Liberty City Stories also shows full detail much farther away, most of all where you are heading. Tuned for "
            "Radeon RX 9070 XT class graphics and a top gaming CPU (1440p, 4x resolution). If it dips, use Ultra.",
        };
        menu::help(kAbout[level]);
    }
    ImGui::BeginDisabled(settings.noPopIn);
    changed |= menu::slider("Draw distance", &settings.drawDistance, 1.0f, 6.0f, "%.1fx");
    menu::help("Keeps buildings and objects detailed farther away. 1.0x is the original; above 3x is experimental and can "
               "reduce performance. Ultra and High fidelity set it themselves.");
    ImGui::EndDisabled();
    {
        float percent = settings.haze * 100.0f;
        if (menu::slider("Distance haze", &percent, 0.0f, 100.0f, "%.0f%%"))
        {
            settings.haze = percent / 100.0f;
            changed = true;
        }
        menu::help("With a longer draw distance: 100% is as hazy as the original game, 0% nearly clear. The haze hides far "
                   "parts of the city that the game leaves out.");
    }
    {
        // Ultra and High fidelity use 2x at least (storiesTrafficDistance).
        const float least = settings.noPopIn ? 2.0f : 1.0f;
        float traffic = std::max(settings.trafficDistance, least);
        if (menu::slider("Cars and pedestrians", &traffic, least, 3.0f, "%.1fx"))
        {
            settings.trafficDistance = traffic;
            changed = true;
        }
    }
    menu::help("How far away cars and pedestrians appear. There are not more of them: the games allow only so many, so at 3x "
               "the streets close by are emptier. Ultra and High fidelity start at 2x.");
    changed |= menu::toggle("Prefer high-detail models", &settings.preferHighDetailModels);
    menu::help("Draws world objects with their most detailed model at any distance. Can increase CPU and GPU load.");

    menu::section("Effects");
    // The game's motion blur: the picture before is blended over each new one,
    // so it smears badly on a modern panel. Off skips that draw; the tint and
    // the glow have settings of their own.
    // Parked: the Modern blur is withdrawn from the menu (it smears the HUD on
    // frames where the game draws the HUD after the copy that carries the
    // overlay mask to the display - see the note in the renderer). The code is
    // still here and PS2X_MODERN_BLUR=1 still drives it for testing.
    static const char *kMotionBlur[] = {"PS2 (original)", "Off"};
    int motionBlur = std::clamp(static_cast<int>(settings.motionBlur), 0, 1);
    if (menu::choice("Motion blur", &motionBlur, kMotionBlur, IM_ARRAYSIZE(kMotionBlur)))
    {
        settings.motionBlur = static_cast<PS2HostSettings::MotionBlur>(motionBlur);
        changed = true;
    }
    menu::help("PS2 blends the previous picture over each new one, as the console did. Off keeps the picture sharp. Colours "
               "are not affected.");
    changed |= menu::toggle("Colour grading", &settings.colourGrading);
    menu::help("The game's own colour tint, which changes with the time of day and the weather.");
    changed |= menu::toggle("Glow (Vice City)", &settings.glow);
    menu::help("Vice City Stories' soft glow around bright areas. Off is a little faster.");
    changed |= menu::toggle("PS2 flicker filter", &settings.flickerFilter);
    menu::help("The console's own softening of the picture, made for old televisions.");
    return changed;
}

bool PS2DebugPanel::drawGamepadPage()
{
    namespace pc = ps2controls;
    PS2HostSettings &settings = ps2HostSettings();
    bool changed = false;
    // Which controller to use when several are connected (e.g. a DualSense plus
    // Steam's virtual pad for it).
    const int activePad = ps2ActiveGamepad();
    const std::string current = settings.controllerName.empty() ? std::string("Automatic") : settings.controllerName;
    if (menu::beginList("Controller", current.c_str()))
    {
        if (ImGui::Selectable("Automatic (last controller used)", settings.controllerName.empty()))
        {
            settings.controllerName.clear();
            changed = true;
        }
        for (int i = 0; i < 4; ++i)
        {
            if (!IsGamepadAvailable(i))
                continue;
            const std::string name = ps2GamepadName(i);
            // A keyboard or mouse posing as a joystick (no mapping): selectable
            // to pin, but it cannot respond, so say so.
            const bool real = ps2IsRealGamepad(i);
            ImGui::PushID(i);
            if (ImGui::Selectable(real ? name.c_str() : (name + "  (not a gamepad)").c_str(), settings.controllerName == name))
            {
                settings.controllerName = name;
                changed = true;
            }
            if (!real && ImGui::IsItemHovered())
                ImGui::SetTooltip("Connected, but GLFW has no gamepad mapping for it, so it\n"
                                  "cannot send input. Usually a keyboard or mouse exposing a\n"
                                  "phantom joystick node - pick a real controller (or Automatic).");
            ImGui::PopID();
        }
        menu::endList();
    }
    {
        const std::string about = "Automatic takes the controller used last. " +
                                  (activePad >= 0 ? "In use now: " + std::string(ps2GamepadName(activePad)) + "."
                                                  : std::string("None is connected now."));
        menu::help(about.c_str());
    }
    if (changed)
        ps2SetPreferredGamepad(settings.controllerName);

    static const char *const kPromptSets[] = {"Automatic", "Xbox", "Steam", "Keyboard", "DualSense (PS5)", "DualShock 4",
                                              "Switch", "Original (PS2)"};
    int prompts = static_cast<int>(settings.buttonPrompts);
    if (menu::choice("Button prompts", &prompts, kPromptSets, IM_ARRAYSIZE(kPromptSets)))
    {
        settings.buttonPrompts = static_cast<PS2HostSettings::ButtonPrompts>(prompts);
        changed = true;
        ps2ModsRefresh();
    }
    menu::help("Automatic follows the controller or keyboard in use; every button icon and name in the game changes with it, "
               "the tutorials' too. Original keeps the game's own art and that of texture packs.");
    menu::beginPlain("prompt-preview");
    drawPromptSetPreview();
    menu::endPlain();

    static const char *kLayouts[] = {"Classic (PS2)", "Modern", "Custom"};
    int layout = static_cast<int>(settings.gamepadLayout);
    if (menu::choice("Layout", &layout, kLayouts, IM_ARRAYSIZE(kLayouts)))
    {
        settings.gamepadLayout = static_cast<pc::GamepadLayout>(layout);
        if (settings.gamepadLayout != pc::GamepadLayout::Custom)
            pc::presetGamepad(settings.gamepadLayout, settings.gamepadMap);
        changed = true;
    }
    menu::help("Modern, after GTA 6: the triggers drive and shoot, A / Cross is the handbrake, RB / R1 shoots from vehicles, X and B / Square and Circle look left and right there. Custom: your own, in the lists below.");
    if (pc::forklift() != pc::kNone)
        menu::info("In a forklift the right stick raises and lowers the forks (Classic: the D-pad).");

    if (ps2GyroSupported())
    {
        menu::section("Motion aiming");
        static const char *const kGyro[] = {"Off", "While aiming", "Always"};
        int gyro = static_cast<int>(settings.gyro);
        if (menu::choice("Turn the controller to look", &gyro, kGyro, IM_ARRAYSIZE(kGyro)))
        {
            settings.gyro = static_cast<PS2HostSettings::Gyro>(gyro);
            changed = true;
        }
        menu::help("On foot, with a DualSense or DualShock 4: turning the controller itself moves the camera. "
                   "Lay it down for a second if the camera drifts."
#if defined(_WIN32)
                   " On Windows this needs the USB cable."
#endif
        );
        ImGui::BeginDisabled(settings.gyro == PS2HostSettings::Gyro::Off);
        changed |= menu::slider("Motion sensitivity", &settings.gyroSensitivity, 0.25f, 8.0f, "%.2f", true);
        menu::help("1.00: the camera turns exactly as far as the controller.");
        static const char *const kWithStick[] = {"Stick only", "Both together"};
        int withStick = settings.gyroWithStick ? 1 : 0;
        if (menu::choice("While the right stick is moved", &withStick, kWithStick, IM_ARRAYSIZE(kWithStick)))
        {
            settings.gyroWithStick = withStick != 0;
            changed = true;
        }
        menu::help("Stick only: turning the controller does nothing until you let go of the stick. Both together: the stick "
                   "turns the camera and the controller's motion is added, for big turns with the stick and fine aim by hand.");
        changed |= menu::toggle("Invert motion up / down", &settings.gyroInvertY);
        ImGui::EndDisabled();
    }

    // Waiting for a controller button for an action.
    if (m_padCaptureContext >= 0)
    {
        uint32_t down = 0u;
        for (int b = 0; b < pc::kHostButtonCount; ++b)
            down |= ps2HostButtonDown(b) ? 1u << b : 0u;
        const uint32_t pressed = down & ~std::exchange(m_padCaptureDown, down);
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            m_padCaptureContext = -1;
        else if (pressed != 0u)
        {
            int(&map)[pc::kHostButtonCount] = settings.gamepadMap[m_padCaptureContext];
            int bound[2];
            padActionButtons(map, m_padCaptureAction, bound);
            pc::bindPadAction(map, m_padCaptureAction, std::countr_zero(pressed), bound[m_captureSlot]);
            settings.gamepadLayout = pc::GamepadLayout::Custom;
            m_padCaptureContext = -1;
            changed = true;
        }
    }
    menu::section("Buttons");
    menu::info(activePad >= 0 ? "Choose a button, then press the new one on the controller (Esc: cancel). Two actions that want the "
                                "same button trade places. A right click clears one."
                              : "Connect a controller to change its buttons.");
    ImGui::BeginDisabled(activePad < 0 && std::getenv("PS2X_HOST_BUTTON_TEST") == nullptr);
    static const char *const kTitles[pc::kContextCount] = {"On foot", "In a vehicle", "In menus"};
    for (int context = 0; context < pc::kContextCount; ++context)
    {
        menu::section(kTitles[context]);
        changed |= drawPadActions(context);
    }
    ImGui::EndDisabled();
    return changed;
}

// One row per action the game knows in `context`, with the controller
// buttons that reach it. The PS2 button in between stays out of sight.
bool PS2DebugPanel::drawPadActions(int context)
{
    namespace pc = ps2controls;
    PS2HostSettings &settings = ps2HostSettings();
    // In the order one would look for them, not the PS2 pad's.
    static constexpr int kOrder[] = {14, 15, 13, 11, 12, 8, 9, 10, 1, 2, 0, 3, 4, 6, 7, 5};
    bool changed = false;
    ImGui::PushID(context);
    if (ImGui::BeginTable("pad-actions", 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX))
    {
        ImGui::TableSetupColumn("Action", 0, 1.5f);
        ImGui::TableSetupColumn("Button", 0, 1.0f);
        ImGui::TableSetupColumn("Alternate", 0, 1.0f);
        ImGui::TableHeadersRow();
        for (const int action : kOrder)
        {
            const char *name = pc::padActionName(context, action);
            if (name == nullptr)
                continue;
            int bound[2];
            padActionButtons(settings.gamepadMap[context], action, bound);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(name);
            for (int slot = 0; slot < 2; ++slot)
            {
                ImGui::TableNextColumn();
                ImGui::PushID(action * 2 + slot);
                const bool capturing = m_padCaptureContext == context && m_padCaptureAction == action && m_captureSlot == slot;
                const int button = bound[slot];
                const std::string label = capturing ? "Press a button..." : button != pc::kNone ? padButtonLabel(button) : "-";
                const bool picture = !capturing && button != pc::kNone && g_promptPreviewIsPad &&
                                     button < static_cast<int>(g_promptPreview.size());
                const ImVec2 at = ImGui::GetCursorScreenPos();
                if (ImGui::Button(((picture ? "" : label) + "##b").c_str(), ImVec2(-FLT_MIN, 0.0f)))
                {
                    m_padCaptureContext = capturing ? -1 : context;
                    m_padCaptureAction = action;
                    m_captureSlot = slot;
                    m_padCaptureDown = ~0u; // a button held now counts once it was let go
                    ImGui::GetIO().ClearInputKeys(); // the menu does not read the controller meanwhile
                }
                if (button != pc::kNone && ImGui::IsItemClicked(ImGuiMouseButton_Right))
                {
                    pc::bindPadAction(settings.gamepadMap[context], action, pc::kNone, button);
                    settings.gamepadLayout = pc::GamepadLayout::Custom;
                    m_padCaptureContext = -1;
                    changed = true;
                }
                if (picture)
                {
                    const ImVec2 size = ImGui::GetItemRectSize(), text = ImGui::CalcTextSize(label.c_str());
                    const float icon = size.y * 0.9f, gap = size.y * 0.25f;
                    const float x = at.x + (size.x - icon - gap - text.x) * 0.5f, y = at.y + (size.y - icon) * 0.5f;
                    ImDrawList *draw = ImGui::GetWindowDrawList();
                    draw->AddImage(static_cast<ImTextureID>(static_cast<uint64_t>(g_promptPreview[button].id)), ImVec2(x, y),
                                   ImVec2(x + icon, y + icon));
                    draw->AddText(ImVec2(x + icon + gap, at.y + (size.y - text.y) * 0.5f), ImGui::GetColorU32(ImGuiCol_Text), label.c_str());
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    ImGui::PopID();
    return changed;
}

bool PS2DebugPanel::drawKeyboardPage()
{
    namespace pc = ps2controls;
    PS2HostSettings &settings = ps2HostSettings();
    bool changed = false;
    menu::section("Mouse");
    changed |= menu::slider("Sensitivity", &settings.mouseSensitivity, 0.05f, 5.0f, "%.2f", true);
    changed |= menu::toggle("Invert vertical look", &settings.mouseInvertY);
    const char *const footCameras[] = {"Stories", "GTA III and Vice City", "San Andreas"};
    changed |= menu::choice("Camera on foot", &settings.footCamera, footCameras, 3);
    menu::help("Stories: you face the way you walk, and turning the camera turns you with it at once. GTA III and Vice City: you always "
               "face where the camera looks while walking, and step sideways and backwards. San Andreas: you face the way you walk and "
               "turn there on your own feet.");
    const char *const vehicleCameras[] = {"San Andreas", "Quick centering", "Stays at its angle", "Free", "GTA III and Vice City"};
    changed |= menu::choice("Camera in vehicles", &settings.mouseVehicleCamera, vehicleCameras, 5);
    menu::help("With the mouse. San Andreas: points where you aim it while the vehicle turns, then drifts back behind it as you drive. "
               "Quick centering: turns with the vehicle and goes back after a moment. Stays at its angle: turns with the vehicle and "
               "never goes back. Free: keeps its direction and never goes back. GTA III and Vice City: always behind the vehicle, "
               "the mouse does not turn it; use the look left / right keys.");
    menu::info("Drive-bys: look to the side with the mouse and hold fire, or hold the look left / right key. The mouse wheel "
               "cycles weapons, or radio stations in a vehicle. Left Alt releases the mouse.");

    // Waiting for a key / mouse button for a binding.
    if (m_captureAction >= 0)
    {
        int captured = pc::kNone;
        if (const int key = GetKeyPressed(); key != 0)
            captured = key;
        for (int button = MOUSE_BUTTON_LEFT; button <= MOUSE_BUTTON_EXTRA && captured == pc::kNone; ++button)
            if (IsMouseButtonPressed(button) && !ImGui::IsAnyItemHovered())
                captured = pc::kMouseBase + button;
        if (captured != pc::kNone)
        {
            settings.keys[m_captureAction][m_captureSlot] = captured;
            m_captureAction = -1;
            changed = true;
        }
    }
    const auto keyTable = [&](const char *id, int first, int last, int extra = pc::kNone)
    {
        if (!ImGui::BeginTable(id, 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_PadOuterX))
            return;
        ImGui::TableSetupColumn("Action");
        ImGui::TableSetupColumn("Key");
        ImGui::TableSetupColumn("Alternate");
        ImGui::TableHeadersRow();
        for (int at = first; at <= last + (extra != pc::kNone ? 1 : 0); ++at)
        {
            const int action = at <= last ? at : extra;
            if (first == 0 && ((action >= pc::MenuAccept && action <= pc::SkipCutscene) || action == pc::MapLegend))
                continue; // the menu keys have their own section
            if (pc::forklift() == pc::kNone && (action == pc::ForkUp || action == pc::ForkDown))
                continue; // Liberty City has none
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(pc::actionName(action));
            for (int slot = 0; slot < 2; ++slot)
            {
                ImGui::TableNextColumn();
                ImGui::PushID(action * 2 + slot);
                const bool capturing = m_captureAction == action && m_captureSlot == slot;
                const std::string label = capturing ? std::string("Press a key...") : pc::bindingName(settings.keys[action][slot]);
                if (ImGui::Button(label.c_str(), ImVec2(-FLT_MIN, 0.0f)))
                {
                    m_captureAction = capturing ? -1 : action;
                    m_captureSlot = slot;
                }
                if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
                {
                    settings.keys[action][slot] = pc::kNone;
                    m_captureAction = -1;
                    changed = true;
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    };
    menu::section("Keys");
    menu::info("Choose a binding, then press a key or mouse button. A right click clears it.");
    keyTable("keys", 0, pc::kActionCount - 1);
    menu::section("Menu keys");
    menu::info("For the game's own menus, apart from the keys above. On the map the wheel zooms, a left click "
               "sets the target and a right click shows or hides the legend. Skip cutscene works during cutscenes only.");
    keyTable("menu-keys", pc::MenuAccept, pc::SkipCutscene, pc::MapLegend);
    if (menu::action("Restore the default keys"))
    {
        pc::defaultKeys(settings.keys);
        m_captureAction = -1;
        changed = true;
    }
    return changed;
}

bool PS2DebugPanel::drawGameplayPage()
{
    PS2HostSettings &settings = ps2HostSettings();
    bool changed = false;
    int defaultTint = 0, defaultAccent = 0; // the game's own colours
    const bool haveColours = ps2RadioWheelDefaultColours(defaultTint, defaultAccent);

    changed |= menu::toggle("Free aim", &settings.freeAim);
    menu::help("On foot with a gun, the aim button aims where the camera looks (crosshair) instead of locking on. Keyboard "
               "and mouse and the Modern/Custom gamepad layouts; the Classic layout keeps the PS2 lock-on. The sniper rifle "
               "keeps its scope: look with the mouse or the right stick, zoom with W and S or the mouse wheel.");
    if (settings.freeAim)
    {
        changed |= menu::choice("Crosshair", &settings.crosshair, kPs2Crosshairs, kPs2CrosshairCount);
        menu::help("What marks the point aimed at. Vice City is like the one of the PC version. Below: all of them, in the size "
                   "they have in the game; click one to pick it.");
        changed |= menu::slider("Crosshair size", &settings.crosshairSize, 0.5f, 3.0f, "%.1fx");
        menu::help("1.0x is the normal size. It also grows with the picture, so it looks the same at every resolution.");
        menu::beginPlain("crosshair-preview");
        changed |= drawCrosshairPreview(settings.crosshair, settings.crosshairSize);
        menu::endPlain();
    }
    changed |= menu::toggle("Mission retry", &settings.missionRetry);
    menu::help("When a mission fails (also wasted / busted), a screen asks whether to retry it. Confirm takes you back to the "
               "mission's start marker and the game starts it again from the beginning. It appears once you can move again "
               "(after a respawn or a tutorial).");
    changed |= menu::toggle("Autosave after missions", &settings.autosave);
    menu::help("Saves to slot 1 (\"Autosave\") after the mission ends and you regain control. Existing slot 1 saves are backed "
               "up and moved to the first free slot. Off: slot 1 is a normal slot again.");

    menu::section("Navigation");
    changed |= menu::toggle("GPS route", &settings.gpsRoute);
    menu::help("In a vehicle, the radar shows the road route to the mission marker, and to the marker you place on the pause "
               "map (Enter, then Space). Where both share a road each takes half its width.");
    if (haveColours)
    {
        changed |= menu::colour("Mission route colour", &settings.gpsColour, defaultAccent);
        changed |= menu::colour("Map target route colour", &settings.gpsTargetColour, defaultTint);
        changed |= menu::toggle("Remove the map target when you reach it", &settings.mapTargetAutoClear);
        changed |= menu::slider("Map scroll speed", &settings.mapScrollSpeed, 1.0f, 8.0f, "%.1fx");
        menu::help("Pause map, keys and stick (1.0x = the game's). With the mouse captured the map follows the mouse and a left "
                   "click places the target.");
    }

    menu::section("Radio wheel");
    changed |= menu::toggle("Radio wheel", &settings.radioWheel);
    menu::help("In a vehicle, hold the radio button (L1) to pick a station from a wheel with the right stick or the mouse; "
               "let go to tune. A tap still changes station.");
    changed |= menu::slider("Game speed while open", &settings.radioWheelSlowMo, 0.01f, 1.0f, "%.2fx", true);
    menu::help("1.00x = normal speed. Lower is slower (default 0.02x).");
    if (haveColours)
    {
        changed |= menu::colour("Background tint", &settings.radioWheelTint, defaultTint);
        menu::help("For both wheels.");
        changed |= menu::colour("Name and ring colour", &settings.radioWheelAccent, defaultAccent);
        menu::help("For both wheels.");
        static const char *fonts[] = {"Modern", "Original"};
        changed |= menu::choice("Name font", &settings.nameFontStyle, fonts, 2);
        menu::help("The station and weapon names in the middle of the wheels. Original is the game's own font.");
    }

    menu::section("Weapon wheel");
    changed |= menu::toggle("Weapon wheel", &settings.weaponWheel);
    menu::help("On foot, hold the weapon-cycle button (L2 / R2, or LB / RB with Modern controls) to pick a weapon from a "
               "wheel; let go to switch. A tap still cycles weapons. Uses the radio wheel's background and colours.");
    changed |= menu::slider("Game speed while open##weapon", &settings.weaponWheelSlowMo, 0.01f, 1.0f, "%.2fx", true);
    menu::help("1.00x = normal speed. Lower is slower (default 0.02x).");
    {
        int scrollMode = settings.scrollOpensWheel ? 0 : 1;
        static const char *scrollModes[] = {"Opens the weapon wheel", "Cycles weapons"};
        if (menu::choice("Mouse wheel", &scrollMode, scrollModes, 2))
        {
            settings.scrollOpensWheel = scrollMode == 0;
            changed = true;
        }
        menu::help("On foot. In a vehicle the mouse wheel opens the radio wheel, or changes the station while that is off; "
                   "in a scope or the camera it zooms.");
    }
    int iconColour = 0, iconHighlight = 0;
    bool defaultTwoTone = false;
    if (ps2WeaponWheelDefaultIconColours(iconColour, iconHighlight, defaultTwoTone))
    {
        static const char *styles[] = {"Modern", "Original"};
        changed |= menu::choice("Icon style", &settings.weaponIconStyle, styles, 2);
        menu::help("Original is the game's own weapon icons.");
        changed |= menu::colour("Icon colour", &settings.weaponIconColour, iconColour);
        static const char *gradients[] = {"Default", "Off", "On"};
        int gradient = settings.weaponIconTwoTone < 0 ? 0 : settings.weaponIconTwoTone + 1;
        if (menu::choice("Icon gradient", &gradient, gradients, 3))
        {
            settings.weaponIconTwoTone = gradient - 1;
            changed = true;
        }
        menu::help("Each icon blends from the icon colour (bottom left) to the second colour (top right).");
        const bool twoTone = settings.weaponIconTwoTone >= 0 ? settings.weaponIconTwoTone != 0 : defaultTwoTone;
        ImGui::BeginDisabled(!twoTone);
        changed |= menu::colour("Second icon colour", &settings.weaponIconHighlight, iconHighlight);
        ImGui::EndDisabled();
        if (menu::action("Open my icons folder"))
            ps2OpenFolder(ps2WeaponWheelPlayerIconFolder());
        menu::help("Your own icons go in that folder, named after the weapon (Pistol.png, AK-47.png, Brass_Knuckles.png ...): a "
                   "white or light icon with a dark outline on a transparent background. They replace the style's icon; the "
                   "wheel recolours them. Restart the game after adding icons.");
    }
    return changed;
}

bool PS2DebugPanel::drawModsPage()
{
    PS2HostSettings &settings = ps2HostSettings();
    menu::info("Put each mod in its own folder inside the mods folder. PCSX2 texture packs for this game work as they are.\n%s",
               ps2ModsDirectory().c_str());
    if (!ps2HostSettingsGpuRenderer() && !g_gsVulkanActive.load(std::memory_order_relaxed))
        menu::warn("Texture packs need the OpenGL or Vulkan renderer.");
    if (menu::action("Open the mods folder"))
        ps2ModsOpenFolder();
    if (menu::action("Look for new mods"))
        ps2ModsRefresh();
    if (menu::toggle("Apply .pnach memory patches", &settings.pnachCheats))
        ps2HostSettingsSave();

    menu::section("Installed");
    const auto &mods = ps2Mods();
    if (mods.empty())
        menu::info("No mods installed.");
    std::string toggled;
    bool toggleTo = false;
    for (const PS2ModInfo &mod : mods)
    {
        bool enabled = mod.enabled;
        ImGui::PushID(mod.name.c_str());
        if (menu::toggle(mod.name.c_str(), &enabled))
        {
            toggled = mod.name;
            toggleTo = enabled;
        }
        ImGui::PopID();
        std::string contents;
        if (mod.textures)
            contents = std::to_string(mod.textures) + " replacement textures. ";
        if (mod.patches)
            contents += std::to_string(mod.patches) + " memory patches.";
        menu::help(contents.empty() ? "Nothing in it that this version can use." : contents.c_str());
    }
    if (!toggled.empty())
        ps2ModsSetEnabled(toggled, toggleTo); // after drawing: rebuilds the list
    return false;
}

bool PS2DebugPanel::drawMusicPage()
{
    PS2HostSettings &settings = ps2HostSettings();
    bool changed = false;
    if (!ps2MusicStationSupported())
    {
        menu::info("Custom soundtracks are not available for this game.");
        return false;
    }
    const InputDeviceKind device = activeInputDevice();
    menu::info("Your own music as a radio station, like the PC versions of GTA III and Vice City. It plays on the game's unused "
               "\"CUSTOM SOUNDTRACKS\" station while you are in a vehicle. %s on the %s.",
               trackSkipPrompt(device), inputDeviceName(device));
    changed |= menu::toggle("Custom soundtracks", &settings.musicStation);
    menu::help("Plays the music folder on the unused station past the real ones.");
    float volume = settings.musicStationVolume * 100.0f;
    if (menu::slider("Music volume", &volume, 0.0f, 100.0f, "%.0f%%"))
    {
        settings.musicStationVolume = volume / 100.0f;
        changed = true;
    }
    if (menu::toggle("Shuffle", &settings.musicShuffle))
    {
        changed = true;
        ps2MusicStationRescan();
    }
    if (menu::toggle("Radio off button", &settings.radioOffEnabled))
    {
        changed = true;
        if (!settings.radioOffEnabled)
            ps2MusicStationSetRadioOff(false); // don't strand the radio off
    }
    menu::help("Hold D-pad Down, or press M, to turn the radio off.");
    if (menu::action("Open the music folder"))
        ps2OpenFolder(ps2MusicStationDirectory());
    menu::help(ps2MusicStationDirectory().c_str());
    if (menu::action("Look for new music"))
        ps2MusicStationRescan();
    menu::info("%zu tracks (MP3, OGG, FLAC, WAV)", ps2MusicStationTrackCount());
    return changed;
}

bool PS2DebugPanel::drawCheatsPage()
{
    PS2HostSettings &settings = ps2HostSettings();
    bool changed = false;
    if (ps2CheatsBusy())
        menu::warn("A cheat is waiting: it happens when you are back in the game.");
    changed |= menu::toggle("Type cheat words on the keyboard", &settings.typedCheats);
    menu::help("Type a cheat's word while playing, as on PC.");
    menu::section("Cheats");
    if (ps2CheatsCount() == 0)
        menu::info("No cheats for this game.");
    for (int i = 0; i < ps2CheatsCount(); ++i)
    {
        const Ps2Cheat *cheat = ps2CheatsAt(i);
        ImGui::PushID(i);
        if (menu::action(cheat->name, cheat->word))
            ps2CheatsActivate(i);
        ImGui::PopID();
        menu::help("Happens as soon as you are back in the game. As on the console, cheats are noted in the game's stats, and some "
                   "cannot be undone until you reload.");
    }
    return changed;
}

static const char *achievementKindName(const std::string &kind)
{
    static const std::map<std::string, const char *> kNames = {{"Side", "Side jobs"}, {"Collect", "Collecting"},
                                                               {"Stat", "Milestones"}, {"Quirky", "Odds and ends"},
                                                               {"Capstone", "The big ones"}, {"Challenge", "Hidden challenges"}};
    const auto it = kNames.find(kind);
    return it != kNames.end() ? it->second : kind.c_str();
}

bool PS2DebugPanel::drawAchievementsPage(PS2Runtime &runtime)
{
    PS2HostSettings &settings = ps2HostSettings();
    bool changed = false;
    if (!ps2AchievementsLoaded())
    {
        menu::info("No achievements found: put achievements.toml beside the game.");
        return false;
    }
    const std::vector<Ps2AchievementView> view = ps2AchievementsView();
    int points = 0, totalPoints = 0;
    for (const Ps2AchievementView &row : view)
    {
        totalPoints += row.points;
        points += row.unlocked ? row.points : 0;
    }
    menu::achievementSummary(ps2AchievementsUnlocked(), static_cast<int>(view.size()), points, totalPoints);
    if (ps2AchievementsCheating())
        menu::warn("Cheats are on, so nothing will unlock.");
    else if (ps2AchievementsCheatBlocked())
        menu::warn("Something was earned while cheating, so it was not counted.");

    const char *const when[] = {"Automatic", "Always", "Never"};
    changed |= menu::choice("Pop-ups", &settings.achievementPopups, when, 3);
    menu::help(ps2AchievementsLauncherShows()
                   ? "Automatic: RecompLauncher is running and says it shows them, so the game does not. Choose Always if you see none."
                   : "Automatic: the game shows them, unless it was started from RecompLauncher, which has its own. Choose Always if you see none.");
    ImGui::BeginDisabled(settings.achievementPopups == 2);
    const char *const corners[] = {"Top right", "Top left", "Bottom right", "Bottom left"};
    if (menu::choice("Pop-up position", &settings.achievementPopupCorner, corners, 4))
    {
        changed = true;
        if (ps2AchievementsPopups().empty())
            ps2AchievementsShowExample();
    }
    menu::help("The corner of the screen where pop-ups appear. Changing it shows an example there.");
    const char *const sounds[] = {"Off", "This game's", "Classic", "Your own"};
    if (menu::choice("Pop-up sound", &settings.achievementSound, sounds, 4))
    {
        changed = true;
        if (settings.achievementSound != 0)
            ps2AchievementsShowExample();
    }
    menu::help(settings.achievementSound == 3 && !menu::hasOwnUnlockSound()
                   ? "There is no unlock.wav, unlock.ogg or unlock.mp3 in your folder yet, so this game's is played. The folder opens below."
                   : "This game's was made for it, Classic is a short chime like a console's, and Your own is a file you put in the folder below. "
                     "Changing it plays the sound.");
    ImGui::EndDisabled();
    if (menu::action("Show an example"))
        ps2AchievementsShowExample();
    menu::help("Shows what a pop-up looks and sounds like. Nothing is unlocked.");
    if (menu::action("Open the folder for your own sound"))
        ps2OpenFolder(menu::achievementFolder());
    menu::help("Put a sound named unlock.wav, unlock.ogg or unlock.mp3 there and set Pop-up sound to Your own. Your own pictures go there "
               "too; a note in the folder says more.");

    // By kind, in the order the set has them.
    std::vector<std::string> kinds;
    for (const Ps2AchievementView &row : view)
        if (std::find(kinds.begin(), kinds.end(), row.category) == kinds.end())
            kinds.push_back(row.category);
    for (const std::string &kind : kinds)
    {
        int done = 0, all = 0;
        for (const Ps2AchievementView &row : view)
            if (row.category == kind)
                ++all, done += row.unlocked ? 1 : 0;
        const std::string note = std::to_string(done) + " of " + std::to_string(all);
        menu::section(achievementKindName(kind), note.c_str());
        for (const Ps2AchievementView &row : view)
        {
            if (row.category != kind)
                continue;
            ImGui::PushID(static_cast<int>(row.id));
            menu::achievement(row.title.c_str(), row.description.c_str(), row.picture.c_str(), row.points, row.unlocked,
                              row.hasProgress ? row.progress.c_str() : "");
            ImGui::PopID();
            menu::help(row.description.c_str());
        }
    }

    menu::section("More");
    ImGui::BeginDisabled(ps2AchievementsUnlocked() == 0);
    const bool forget = menu::action("Forget every unlock");
    ImGui::EndDisabled();
    menu::help("Starts the list from nothing again. What your save already shows as done unlocks again when you load it.");
    if (forget)
        ImGui::OpenPopup("Forget every unlock?");
    ImGui::SetNextWindowPos(ImVec2(GetScreenWidth() * 0.5f, GetScreenHeight() * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f * menu::unit(), 16.0f * menu::unit()));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * menu::unit(), 6.0f * menu::unit()));
    if (ImGui::BeginPopupModal("Forget every unlock?", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar))
    {
        ImGui::TextUnformatted("Forget every unlock?");
        ImGui::TextDisabled("Their counts start from nothing too. RecompLauncher keeps its own.");
        ImGui::Spacing();
        const ImVec2 size(150.0f * menu::unit(), 0.0f);
        if (ImGui::Button("Forget", size))
        {
            ps2AchievementsReset();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Keep", size) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
            ImGui::CloseCurrentPopup();
        ImGui::SetItemDefaultFocus();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);

    static bool s_tools = false;
    menu::toggle("Address tools", &s_tools);
    menu::help("For writing achievements: search the game's memory for a value, and watch addresses while you play.");
    if (s_tools)
    {
        menu::beginPlain("address-tools");
        drawAddressTools(runtime);
        menu::endPlain();
    }
    return changed;
}

bool PS2DebugPanel::drawReportPage()
{
    static std::string s_reportPath, s_reportError;
    menu::info("If the game freezes, crashes or misbehaves, choose Save a debug report and send the file it makes (in the logs "
               "folder). After a freeze or crash, restart the game first and also send session-previous.log: it holds the run "
               "that went wrong.");
    if (menu::action("Save a debug report"))
    {
        const int monitor = GetCurrentMonitor();
        std::string display = "Window: " + std::to_string(GetScreenWidth()) + "x" + std::to_string(GetScreenHeight()) +
                              ", monitor " + std::to_string(GetMonitorWidth(monitor)) + "x" +
                              std::to_string(GetMonitorHeight(monitor)) + " @ " +
                              std::to_string(GetMonitorRefreshRate(monitor)) + " Hz" +
                              (IsWindowFullscreen() ? ", fullscreen" : "") + "\n";
        display += "Controllers:";
        bool anyPad = false;
        for (int pad = 0; pad < 4; ++pad)
            if (IsGamepadAvailable(pad))
            {
                display += std::string("\n  ") + std::to_string(pad) + ": " + ps2GamepadName(pad);
                anyPad = true;
            }
        display += anyPad ? "\n" : " none (keyboard and mouse)\n";
        s_reportError.clear();
        s_reportPath = ps2WriteDebugReport(display, s_reportError);
    }
    if (!s_reportPath.empty())
        menu::info("Saved: %s", s_reportPath.c_str());
    if (!s_reportError.empty())
        menu::warn("%s", s_reportError.c_str());
    if (menu::action("Open the logs folder"))
        ps2OpenFolder(ps2LogDirectory().string());
    if (menu::action("Copy the log to the clipboard"))
        SetClipboardText(ps2LogCaptureTail(256u * 1024u).c_str());
    static const std::filesystem::path s_lastCrash = ps2LogLastCrashReport();
    if (!s_lastCrash.empty())
        menu::warn("A crash report from an earlier session: %s\nSend it (and the .dmp beside it on Windows) with "
                   "session-previous.log.",
                   s_lastCrash.filename().string().c_str());

    menu::section("Slow or uneven?");
    bool recording = ps2PerfRecordingOn();
    if (menu::toggle("Record frame timings", &recording))
        ps2PerfRecordingSet(recording);
    menu::help("Writes logs/perf-<date>-<time>.txt every 5 s while on: game and host frame rates, frame pacing and audio. Turn "
               "it on, play the slow part, turn it off, send the file.");

    menu::section("Right now");
    menu::info("Game: %.0f fps", ps2LogRecentFps());
    if (ps2LogSecondsSinceFrame() > 2.0)
        menu::warn("No new frame for %.0f s.", ps2LogSecondsSinceFrame());
    menu::info("Renderer: %s", g_gsVulkanActive.load(std::memory_order_relaxed) ? "Vulkan (experimental)"
                               : ps2HostSettingsGpuRenderer()                   ? "GPU"
                                                                                : "CPU (software)");
    menu::info("GPU: %s", ps2HostSettingsGpuInfo().c_str());
    menu::info("This session's log: %s", ps2LogSessionPath().string().c_str());

    menu::section("Developer tools");
    if (menu::action("Runtime debugger", "F1"))
        m_visible = true;
    menu::info("Trace switches are environment variables set before starting the game (for example PS2X_RADIO_TRACE=1); the "
               "report lists every PS2X_ switch that was set.");
    return false;
}

void PS2DebugPanel::drawSettingsMenu(PS2Runtime &runtime)
{
    const bool launch = g_ps2LaunchMenuPending.load(std::memory_order_relaxed);
    const bool capturing = m_captureAction >= 0 || m_padCaptureContext >= 0;
    g_padCapture = m_padCaptureContext >= 0;
    bool changed = false, open = true;

    struct Page
    {
        const char *name;
        const char *tabs[5];
        int count;
    };
    static const Page kPages[] = {{"Options", {"Display", "Graphics", "Gamepad", "Keyboard", "Gameplay"}, 5},
                                  {"Extras", {"Mods", "Music", "Cheats", "Achievements"}, 4},
                                  {"Help", {"Report a problem"}, 1}};
    constexpr int kPageCount = static_cast<int>(std::size(kPages));

    // Opening: the title page. PS2X_SETTINGS_PAGE=<page>.<tab> for UI checks.
    if (!m_menuShown)
    {
        m_menuShown = true;
        m_menuPage = -1;
        static bool s_first = true;
        if (const char *page = std::exchange(s_first, false) ? std::getenv("PS2X_SETTINGS_PAGE") : nullptr)
            if (std::sscanf(page, "%d.%d", &m_menuPage, &m_menuTab) >= 1)
                m_menuPage = std::clamp(m_menuPage, -1, kPageCount - 1);
        menu::focusList(true);
        if (!launch)
            menu::sound(menu::Cue::Open);
    }

    menu::begin(!capturing);

    // Leaving the game ends the process either way, but where that lands you
    // depends on who started it: the launcher brings the selection back, while a
    // game run on its own really does go to the desktop.
    const bool fromLauncher = ps2HostLaunchedFromLauncher();
    const char *entries[] = {launch ? "Start game" : "Resume", kPages[0].name, kPages[1].name, kPages[2].name,
                             fromLauncher ? "Game select" : "Quit"};
    const char *leaveTitle = fromLauncher ? "Return to game select?" : "Quit to desktop?";
    bool leave = false;
    const int chosen = menu::list(entries, IM_ARRAYSIZE(entries), m_menuPage < 0 ? -1 : m_menuPage + 1);
    if (chosen == 0 || (launch && ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false)))
    {
        if (launch)
        {
            ps2HostSettingsSave(); // also marks the first launch done
            g_ps2LaunchMenuPending.store(false, std::memory_order_relaxed);
        }
        open = false;
    }
    else if (chosen > 0 && chosen <= kPageCount)
    {
        if (m_menuPage != chosen - 1)
            m_menuTab = 0;
        m_menuPage = chosen - 1;
        menu::focusRows();
    }
    else if (chosen > kPageCount)
        leave = true;

    if (m_menuPage >= 0)
    {
        const Page &page = kPages[m_menuPage];
        const int before = m_menuTab;
        m_menuTab = menu::tabs(page.tabs, page.count, std::clamp(m_menuTab, 0, page.count - 1));
        // L1 / R1 or Q / E switch tabs.
        const bool letters = !capturing && !m_menuBusy && !ImGui::GetIO().WantTextInput;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || (letters && ImGui::IsKeyPressed(ImGuiKey_Q, false)))
            m_menuTab = (m_menuTab + page.count - 1) % page.count;
        else if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || (letters && ImGui::IsKeyPressed(ImGuiKey_E, false)))
            m_menuTab = (m_menuTab + 1) % page.count;
        if (m_menuTab != before)
        {
            menu::sound(menu::Cue::Move);
            m_captureAction = -1;
            menu::focusRows();
        }
        const int shown = m_menuPage * 10 + m_menuTab;
        if (shown != 3)
            m_captureAction = -1;
        if (shown != 2)
            m_padCaptureContext = -1;
        menu::beginRows(page.tabs[m_menuTab]);
        switch (shown)
        {
            case 0: changed = drawDisplayPage(); break;
            case 1: changed = drawGraphicsPage(); break;
            case 2: changed = drawGamepadPage(); break;
            case 3: changed = drawKeyboardPage(); break;
            case 4: changed = drawGameplayPage(); break;
            case 10: changed = drawModsPage(); break;
            case 11: changed = drawMusicPage(); break;
            case 12: changed = drawCheatsPage(); break;
            case 13: changed = drawAchievementsPage(runtime); break;
            default: changed = drawReportPage(); break;
        }
        menu::endRows();
    }

    {
        const char *back = backButtonName(activeInputDevice());
        std::string idle;
        if (launch && m_menuPage < 0)
            idle = "Later: pause menu > Display and PC > PC Options";
        else if (m_menuPage >= 0)
            idle = ps2ActiveGamepad() >= 0 && back != nullptr
                       ? std::string("Left / right: change.   L1 / R1: other tabs.   ") + back + ": back."
                       : std::string("Point at a setting to read what it does.   Q / E: other tabs.   Esc: back.");
        menu::helpStrip(idle.c_str());
    }

    if (leave)
        ImGui::OpenPopup(leaveTitle);
    ImGui::SetNextWindowPos(ImVec2(GetScreenWidth() * 0.5f, GetScreenHeight() * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f * menu::unit(), 16.0f * menu::unit()));
    if (ImGui::BeginPopupModal(leaveTitle, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar))
    {
        ImGui::TextUnformatted(leaveTitle);
        ImGui::TextDisabled("%s", launch ? "The game has not started yet." : "Progress since your last save will be lost.");
        ImGui::Spacing();
        const ImVec2 size(150.0f * menu::unit(), 0.0f);
        if (ImGui::Button(fromLauncher ? "Return" : "Quit", size))
        {
            ps2HostSettingsSave();
            runtime.requestStop();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", size) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::SetItemDefaultFocus();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();

    // Circle / B or Esc: from a page to the list, from the list to the game.
    // m_menuBusy: a list or a question was open, which took the button itself.
    const bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (!capturing && !popup && !m_menuBusy && !ImGui::GetIO().WantTextInput)
    {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        {
            if (m_menuPage >= 0 || !launch)
                menu::sound(menu::Cue::Back);
            if (m_menuPage >= 0)
            {
                m_menuPage = -1;
                menu::focusList();
            }
            else if (!launch)
                open = false;
        }
        if (!launch && ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false))
        {
            menu::sound(menu::Cue::Back);
            open = false;
        }
    }
    if (m_menuBusy && !popup && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        menu::sound(menu::Cue::Back);
    m_menuBusy = popup;
    menu::end();

    if (changed)
    {
        ps2HostSettingsApplyRenderer();
        ps2HostSettingsSave();
    }
    if (!open)
    {
        m_captureAction = -1;
        m_padCaptureContext = -1;
        g_padCapture = false;
        m_menuShown = false; // the game may open it again before the next frame
        g_ps2SettingsMenuOpen.store(false, std::memory_order_relaxed);
    }
}
#endif
