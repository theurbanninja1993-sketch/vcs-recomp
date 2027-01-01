#include "runtime/gs/gs_fog.h"
#include "runtime/gs/gs_post_passes.h"
#include "runtime/ps2_retry_screen.h"
#include "runtime/ps2_music_station.h"
#include "runtime/ee_scheduler.h" // beginHostCall (GPS guest queries)
#include "runtime/ps2_radio_wheel.h"
#include "runtime/ps2_weapon_wheel.h"
#include "runtime/ps2_stories_xtx.h"
#include "runtime/ps2_cheats.h"
#include "runtime/ps2_camera.h"
void ps2CameraStreamPush(const Ps2CameraState &camera); // gs_frontend.cpp
void ps2InterpEvent(char event); // gs_frontend.cpp
#include "runtime/ps2_audio.h"
#include "runtime/ps2_mods.h" // ps2CurrentPromptSet (button-prompt text)
#include "runtime/ps2_prompt_art.h" // per-game button-prompt tables
#include "game_overrides.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_music_station.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2_runtime_calls.h"
#include "ps2_stubs.h"
#include "Kernel/Stubs/MPEG.h"
#include "Kernel/Stubs/MemoryCard.h"
#include "runtime/ps2_achievements.h"
#include "stories_mission_challenges.h"
#include "runtime/ps2_log_capture.h"
#include "ps2_syscalls.h"
#include "ps2_log.h"
#include "runtime/ps2_camera.h"
#include "runtime/ps2_platform.h"
#include "raylib.h" // LoadImage: the port's own weapon icons
#include "runtime/ps2_pad.h"
#include "runtime/gs/gs_gpu_backend.h"
#include <algorithm>
#include <fstream>
#include <thread>
#include <cmath>
#include <array>
#include <atomic>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <cstring>
#include <cctype>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <unordered_set>
#include <map>
#include <chrono>
#include <queue>
#include <optional>
#include <vector>

extern std::atomic<uint64_t> g_ps2PresentedFrameCounter;
extern std::atomic<bool> g_ps2Crosshair;
extern std::atomic<bool> g_ps2SettingsMenuOpen; // ps2_host_settings.cpp
extern std::atomic<uint64_t> g_ps2IopFileReads; // ps2_iop_host.cpp: the sound streams come through here
extern std::atomic<uint32_t> g_ps2AudibleVoices[2]; // ps2_iop_host.cpp

// Set when the running game has the 60 FPS patch (the menu shows the option).
std::atomic<bool> g_ps2Fps60Available{false};

extern std::atomic<uint32_t> g_ps2DiscSpeed; // ps2_iop_host.cpp

namespace ps2_game_overrides::detail
{
    void lcsTilesInstall(PS2Runtime &runtime); // stories_tiles.cpp
    void storiesDrawBuffersInstall(PS2Runtime &runtime, uint32_t begin, uint32_t send, uint32_t sendReturn); // stories_tiles.cpp
    // `picture` turns a prompt-atlas cell (ps2PromptHelpSlot) into the text that
    // draws it; without it every key and button is written out.
    std::string helpButtonText(const std::string &entry, const std::string &original, const std::string &set, int context,
                               std::string (*picture)(int slot) = nullptr);

    bool lcsPlayerInVehicle(const uint8_t *rdram)
    {
        if (!rdram)
            return false;
        // SLUS_214.23: 0x00107368 returns Players[PlayerInFocus].ped;
        // 0x00107278 returns ped->vehicle only while ped+0x538 is nonzero.
        // The original helpers use a 0x190-byte player-info stride. Addresses
        // and offsets stay in this identity-scoped module, not the pad backend.
        constexpr uint32_t playerInFocus = 0x003D9BC8u;
        constexpr uint32_t players = 0x00408E40u;
        const uint32_t index = rdram[playerInFocus];
        if (index >= 2u)
            return false;
        auto read32 = [rdram](uint32_t address)
        {
            uint32_t value = 0u;
            std::memcpy(&value, rdram + address, sizeof(value));
            return value;
        };
        const uint32_t ped = read32(players + index * 0x190u);
        if (ped < 0x00100000u || ped > PS2_RAM_SIZE - 0x53Cu || (ped & 3u) != 0u)
            return false;
        if (read32(ped + 0x538u) == 0u)
            return false;
        const uint32_t vehicle = read32(ped + 0x534u);
        return vehicle >= 0x00100000u && vehicle <= PS2_RAM_SIZE - 4u && (vehicle & 3u) == 0u;
    }
}

// Defined in EeScheduler.cpp. The button-text scan gate counts frames, not
// calls (this is reached many times per frame).
extern std::atomic<uint64_t> g_ps2PresentedFrameCounter;
// Full 32 MB button-text scans, reported in the perf log.
std::atomic<uint64_t> g_vcsButtonScans{0};

namespace
{
    std::mutex &registryMutex()
    {
        static std::mutex mutex;
        return mutex;
    }

    std::vector<ps2_game_overrides::Descriptor> &descriptorRegistry()
    {
        static std::vector<ps2_game_overrides::Descriptor> registry;
        return registry;
    }

    bool equalsIgnoreCaseAscii(std::string_view lhs, std::string_view rhs)
    {
        if (lhs.size() != rhs.size())
        {
            return false;
        }

        for (size_t i = 0; i < lhs.size(); ++i)
        {
            const auto l = static_cast<unsigned char>(lhs[i]);
            const auto r = static_cast<unsigned char>(rhs[i]);
            if (std::tolower(l) != std::tolower(r))
            {
                return false;
            }
        }

        return true;
    }

    std::string basenameFromPath(const std::string &path)
    {
        std::error_code ec;
        const std::filesystem::path fsPath(path);
        const std::filesystem::path leaf = fsPath.filename();
        if (leaf.empty())
        {
            return path;
        }
        return leaf.string();
    }

    std::optional<PS2Runtime::RecompiledFunction> resolveHandlerByName(std::string_view handlerName)
    {
        const std::string_view resolvedSyscall = ps2_runtime_calls::resolveSyscallName(handlerName);
        if (!resolvedSyscall.empty())
        {
#define PS2_RESOLVE_SYSCALL(name)                   \
    if (resolvedSyscall == std::string_view{#name}) \
    {                                               \
        return &ps2_syscalls::name;                 \
    }
            PS2_SYSCALL_LIST(PS2_RESOLVE_SYSCALL)
#undef PS2_RESOLVE_SYSCALL
        }

        const std::string_view resolvedStub = ps2_runtime_calls::resolveStubName(handlerName);
        if (!resolvedStub.empty())
        {
#define PS2_RESOLVE_STUB(name)                   \
    if (resolvedStub == std::string_view{#name}) \
    {                                            \
        return &ps2_stubs::name;                 \
    }
            PS2_STUB_LIST(PS2_RESOLVE_STUB)
#undef PS2_RESOLVE_STUB
        }

        return std::nullopt;
    }
}
namespace ps2_game_overrides
{
    AutoRegister::AutoRegister(const Descriptor &descriptor)
    {
        registerDescriptor(descriptor);
    }

    void registerDescriptor(const Descriptor &descriptor)
    {
        if (!descriptor.apply)
        {
            std::cerr << "[game_overrides] ignoring descriptor with null apply callback." << std::endl;
            return;
        }

        std::lock_guard<std::mutex> lock(registryMutex());
        descriptorRegistry().push_back(descriptor);
    }

    bool bindAddressHandler(PS2Runtime &runtime, uint32_t address, std::string_view handlerName)
    {
        const auto resolved = resolveHandlerByName(handlerName);
        if (!resolved.has_value())
        {
            std::cerr << "[game_overrides] unresolved handler '" << handlerName
                      << "' for address 0x" << std::hex << address << std::dec << std::endl;
            return false;
        }

        if (!runtime.replaceFunction(address, resolved.value()))
            return false;
        runtime.eeScheduler().addHostHandler(address);
        return true;
    }

    void applyMatching(PS2Runtime &runtime,
                       const std::string &elfPath,
                       uint32_t entry,
                       uint32_t fileCrc32,
                       bool fileCrcValid)
    {

        std::vector<Descriptor> descriptors;
        {
            std::lock_guard<std::mutex> lock(registryMutex());
            descriptors = descriptorRegistry();
        }

        if (descriptors.empty())
        {
            return;
        }

        const std::string elfName = basenameFromPath(elfPath);
        size_t appliedCount = 0;
        for (const Descriptor &descriptor : descriptors)
        {
            if (!descriptor.apply)
            {
                continue;
            }

            if (descriptor.elfName && descriptor.elfName[0] != '\0')
            {
                if (!equalsIgnoreCaseAscii(descriptor.elfName, elfName))
                {
                    continue;
                }
            }

            if (descriptor.entry != 0u && descriptor.entry != entry)
            {
                continue;
            }

            if (descriptor.crc32 != 0u)
            {
                if (!fileCrcValid || fileCrc32 != descriptor.crc32)
                {
                    continue;
                }
            }

            const char *name = (descriptor.name && descriptor.name[0] != '\0')
                                   ? descriptor.name
                                   : "unnamed";
            RUNTIME_LOG("[game_overrides] applying '" << name << "'");
            descriptor.apply(runtime);
            ++appliedCount;
        }

        if (appliedCount > 0)
        {
            RUNTIME_LOG("[game_overrides] applied " << appliedCount << " matching override(s).");
        }
    }
}

// ---------------------------------------------------------------------------
// Grand Theft Auto: Vice City Stories (NTSC-U, SLUS_215.90)
//
// Lives in this TU (rather than its own file) so the static registration is
// never dropped when ps2_runtime is linked as a static archive.
// ---------------------------------------------------------------------------
namespace
{
    uint32_t vcsRead32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t v = 0u;
        std::memcpy(&v, rdram + (addr & PS2_RAM_MASK), sizeof(v));
        return v;
    }

    uint64_t vcsRead64(const uint8_t *rdram, uint32_t addr)
    {
        uint64_t v = 0u;
        std::memcpy(&v, rdram + (addr & PS2_RAM_MASK), sizeof(v));
        return v;
    }

    void vcsWrite32(uint8_t *rdram, uint32_t addr, uint32_t v)
    {
        std::memcpy(rdram + (addr & PS2_RAM_MASK), &v, sizeof(v));
    }

    void vcsWrite64(uint8_t *rdram, uint32_t addr, uint64_t v)
    {
        std::memcpy(rdram + (addr & PS2_RAM_MASK), &v, sizeof(v));
    }

    // Exact libpkt semantics, translated from the game's own code. The generic
    // runtime stubs also rewrite the open DMA tag's QWC on every pointer move,
    // but this game closes DMA tags natively (0x448AB8: qwc += (cur-tag)/16 - 1),
    // so the generic stubs double-count and corrupt every GIF chain (e.g. the
    // movie's per-macroblock texture uploads).
    //
    // void sceGifPkAddGsAD(sceGifPacket *pkt, u_int addr, u_long data)
    void vcsGifPkAddGsAD(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        const uint32_t pkt = getRegU32(ctx, 4);
        const uint32_t cur = vcsRead32(rdram, pkt);
        vcsWrite64(rdram, cur, GPR_U64(ctx, 6));
        vcsWrite64(rdram, cur + 8u, static_cast<uint64_t>(getRegU32(ctx, 5)));
        vcsWrite32(rdram, pkt, cur + 16u);
        ctx->pc = getRegU32(ctx, 31);
    }

    // void sceGifPkCloseGifTag(sceGifPacket *pkt)
    void vcsGifPkCloseGifTag(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        const uint32_t pkt = getRegU32(ctx, 4);
        const uint32_t tagAddr = vcsRead32(rdram, pkt + 12u);
        uint32_t cur = vcsRead32(rdram, pkt);
        if (tagAddr != 0u)
        {
            uint64_t tag = vcsRead64(rdram, tagAddr);
            uint32_t count = static_cast<uint32_t>(static_cast<int32_t>(cur - tagAddr) >> 3) - 2u;
            const uint32_t flg = static_cast<uint32_t>(tag >> 58) & 3u;
            if (flg != 1u)
            {
                count >>= 1u; // PACKED/IMAGE count qwords, REGLIST counts dwords
            }
            if (flg != 2u)
            {
                uint32_t nreg = static_cast<uint32_t>(tag >> 60);
                if (nreg == 0u)
                {
                    nreg = 16u;
                }
                count = (count + nreg - 1u) / nreg;
            }
            vcsWrite32(rdram, pkt + 12u, 0u);
            vcsWrite64(rdram, tagAddr, tag + count);
        }
        while ((cur & 0xCu) != 0u)
        {
            vcsWrite32(rdram, cur, 0u);
            cur += 4u;
        }
        vcsWrite32(rdram, pkt, cur);
        ctx->pc = getRegU32(ctx, 31);
    }

    // Movie player end-of-stream (0x31A5D0). The game streams exactly the PSS file's
    // byte size, skips its trailing program_end, and instead retries writing
    // 00 00 01 B7 into libmpeg's video ES ring until the IPU has drained room for it.
    // The HLE decoder never reads that ring (so it never drains), and doesn't need the
    // end code there: report it queued and finish the HLE playback instead. Without
    // this the player deadlocks after every movie.
    void vcsMoviePushEndCode(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_stubs::notifyMpegCdStreamEof(runtime);
        setReturnS32(ctx, 1);
        ctx->pc = getRegU32(ctx, 31);
    }

    // Movie player "finished?" (0x31A6A8: PSS ring drained && sceMpegIsEnd). The HLE
    // demuxer accepts data faster than the IPU would, so when the main loop stops
    // presenting, a few decoded fade-out pictures can still be owed to the decoder
    // thread, which then waits forever for a display slot nobody frees. Report done
    // once the HLE stream has ended and been shown (isMpegStreamFinished).
    PS2Runtime::RecompiledFunction g_vcsOrigMovieFinished = nullptr;
    void vcsMovieFinished(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t player = getRegU32(ctx, 4), returnPc = getRegU32(ctx, 31);
        g_vcsOrigMovieFinished(rdram, ctx, runtime);
        ps2_stubs::pumpMpegAudio(rdram, ctx, runtime); // the soundtrack outlasts the demux calls
        if (ctx->pc != returnPc)
            return; // stopped at a checkpoint: $v0 is not the result yet
        if (getRegU32(ctx, 2) == 0u && ps2_stubs::isMpegStreamFinished(player, runtime))
        {
            setReturnS32(ctx, 1);
        }
    }

    // PS2X_COUNT_CALLS=0xA,0xB,...: debug wrapper that counts calls to up to 16 guest
    // functions and prints the counts (and the first calls' args) every 600 frames.
    constexpr int kVcsMaxCounted = 16;
    PS2Runtime::RecompiledFunction g_vcsCountOrig[kVcsMaxCounted]{};
    uint32_t g_vcsCountAddr[kVcsMaxCounted]{};
    std::atomic<uint64_t> g_vcsCountHits[kVcsMaxCounted]{};
    int g_vcsCountUsed = 0;

    void vcsReportCounts()
    {
        static uint64_t s_lastFrame = 0;
        const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        if (frame < s_lastFrame + 600u)
            return;
        s_lastFrame = frame;
        std::ostringstream out;
        out << "[calls] frame=" << frame;
        for (int i = 0; i < g_vcsCountUsed; ++i)
            out << " " << std::hex << g_vcsCountAddr[i] << std::dec << "=" << g_vcsCountHits[i].load();
        std::cerr << out.str() << std::endl;
    }

    template <int N>
    void vcsCountWrapper(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint64_t hit = g_vcsCountHits[N].fetch_add(1u, std::memory_order_relaxed);
        if (hit < 4u)
        {
            std::cerr << "[calls:first] fn=0x" << std::hex << g_vcsCountAddr[N] << " a0=0x" << getRegU32(ctx, 4)
                      << " a1=0x" << getRegU32(ctx, 5) << " a2=0x" << getRegU32(ctx, 6) << " a3=0x" << getRegU32(ctx, 7)
                      << " ra=0x" << getRegU32(ctx, 31) << std::dec << std::endl;
        }
        vcsReportCounts();
        g_vcsCountOrig[N](rdram, ctx, runtime);
    }

    template <int... Is>
    constexpr std::array<PS2Runtime::RecompiledFunction, sizeof...(Is)> vcsMakeCountWrappers(std::integer_sequence<int, Is...>)
    {
        return {&vcsCountWrapper<Is>...};
    }

    void vcsInstallCallCounters(PS2Runtime &runtime)
    {
        const char *env = std::getenv("PS2X_COUNT_CALLS");
        if (!env)
            return;
        static const auto wrappers = vcsMakeCountWrappers(std::make_integer_sequence<int, kVcsMaxCounted>{});
        const char *cursor = env;
        while (*cursor && g_vcsCountUsed < kVcsMaxCounted)
        {
            char *end = nullptr;
            const uint32_t addr = static_cast<uint32_t>(std::strtoul(cursor, &end, 0));
            if (end == cursor)
                break;
            if (PS2Runtime::RecompiledFunction orig = runtime.lookupFunction(addr))
            {
                const int slot = g_vcsCountUsed++;
                g_vcsCountOrig[slot] = orig;
                g_vcsCountAddr[slot] = addr;
                runtime.replaceFunction(addr, wrappers[slot]);
            }
            cursor = (*end == ',') ? end + 1 : end;
        }
    }

    // The player's ped: CWorld::Players[CWorld::PlayerInFocus].m_pPed
    // (FindPlayerPed 0x24A430: 0x4E4910 + index byte 0x4CD128 * 0x190).
    uint32_t vcsPlayerPed(const uint8_t *rdram)
    {
        const uint32_t index = rdram[0x004CD128u];
        uint32_t ped = 0;
        std::memcpy(&ped, rdram + 0x004E4910u + index * 0x190u, 4);
        return (ped >= 0x00100000u && ped <= PS2_RAM_SIZE - 0x900u) ? ped : 0u;
    }

    // Only the focused player's driver seat selects the driving bindings.
    // Other cached ped pointers can refer to NPC drivers while Vic sprints.
    uint32_t findPlayerVehicle(const uint8_t *rdram)
    {
        const uint32_t ped = vcsPlayerPed(rdram);
        if (ped == 0u)
            return 0u;
        uint32_t vehicle, driver;
        std::memcpy(&vehicle, rdram + ped + 0x480u, sizeof(vehicle));
        if (vehicle < 0x00100000u || vehicle > PS2_RAM_SIZE - 0x388u)
            return 0u;
        std::memcpy(&driver, rdram + vehicle + 0x384u, sizeof(driver));
        return driver == ped ? vehicle : 0u;
    }

    // What the vehicle camera does with the mouse (settings).
    enum VehicleCameraMode
    {
        kCameraNatural = 0,        // San Andreas
        kCameraCentres = 1,
        kCameraKeepsAngle = 2,
        kCameraKeepsDirection = 3,
        kCameraFixed = 4           // GTA III and Vice City: the mouse does not turn it
    };
    int vehicleCameraMode()
    {
        // The two that never go back need the mouse to undo them: not for a
        // player who picked up a controller meanwhile.
        const int chosen = ps2HostSettings().mouseVehicleCamera;
        return chosen >= kCameraKeepsAngle && ps2InputDeviceKind() != PS2InputDevice::Keyboard ? kCameraNatural : chosen;
    }

    // How the player walks with the camera (settings).
    enum FootCamera
    {
        kFootTurnsAlong = 0, // turns by what the mouse turns the camera
        kFootFaces = 1,      // GTA III and Vice City: faces where the camera looks, steps sideways and backwards
        kFootFree = 2        // San Andreas: the camera is free, the player faces the way they walk
    };
    // Both games still have the walk of the PC versions for kFootFaces, side and
    // back steps included; only the answer that the mouse turns the camera and
    // the choice of the steps are gone. This is the frame it was last used in.
    uint64_t g_footFacesFrame = 0;
    bool footFacesCamera()
    {
        return g_footFacesFrame != 0u && ps2HostSettings().footCamera == kFootFaces &&
               g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) <= g_footFacesFrame + 4u;
    }
    // The steps for a way walked, 0 forward, left positive; 0: the usual ones.
    // back: the first of the groups playerback, -left, -right and the same for
    // the rocket launcher. (50 and 130 degrees, as in Vice City.)
    uint32_t footSideSteps(float way, uint32_t back, bool rocketLauncher)
    {
        const float turned = std::fabs(way) * 57.29578f;
        if (!(turned >= 50.0f))
            return 0u;
        return back + (rocketLauncher ? 3u : 0u) + (turned > 130.0f ? 0u : way > 0.0f ? 1u : 2u);
    }

    // A camera rising beside a wall turns from its own direction to the one down
    // at the vehicle gradually (share 0..1), not at once.
    void blendTowards(float down[3], const float own[3], float share)
    {
        share = std::clamp(share, 0.0f, 1.0f);
        float v[3], length = 0.0f;
        for (int i = 0; i < 3; ++i)
        {
            v[i] = own[i] * (1.0f - share) + down[i] * share;
            length += v[i] * v[i];
        }
        length = std::sqrt(length);
        if (length > 0.1f && std::isfinite(length))
            for (int i = 0; i < 3; ++i)
                down[i] = v[i] / length;
    }

    // Looking to the side in a vehicle (L2 / R2: keys, pad or a mouse
    // drive-by) is the game's own view: the mouse offset comes off meanwhile,
    // or the camera would turn twice. After a mouse drive-by the offset
    // continues on the side the player was looking at.
    struct VehicleSideView
    {
        bool active = false;
        float after = 0.0f;
        float restYaw = 0.0f, restPitch = 0.0f; // the player's own angle before it
        // True while the game's side view is on; yaw / pitch are adjusted.
        bool update(const PSPadBackend &pad, bool hasSideViews, float &yaw, float &pitch, uint32_t &idleUpdates)
        {
            constexpr float kSide = 1.5707963f;
            if (hasSideViews && pad.lookingSideways())
            {
                if (!active)
                    restYaw = yaw, restPitch = pitch;
                active = true;
                after = static_cast<float>(pad.sideFire()) * kSide;
                yaw = pitch = 0.0f;
                return true;
            }
            if (active)
            {
                active = false;
                yaw = after;
                // A glance with the look keys: the two that never go back return to
                // the angle that was chosen, the others look ahead again (San
                // Andreas resets its camera when the key is let go).
                const int mode = vehicleCameraMode();
                if (mode == kCameraFixed)
                    yaw = 0.0f;
                else if (after == 0.0f && (mode == kCameraKeepsAngle || mode == kCameraKeepsDirection))
                    yaw = restYaw, pitch = restPitch;
                idleUpdates = 0;
            }
            return false;
        }
    };

    // The offset from the game's vehicle camera, once per camera update.
    //
    // Mouse look feels right when the view stays where the mouse pointed it
    // and the vehicle turns underneath. The offset is relative to the game's camera, which turns
    // with the vehicle, so whatever that camera turned since the last update
    // comes off it again; otherwise every steer drags the view off its aim.
    //
    // Natural: a second after the mouse stopped the view drifts back behind the
    // vehicle, driven by the distance travelled alone, as if the camera were
    // towed. A parked vehicle's camera stays put. (The behaviour players know
    // from the PC version of San Andreas.)
    struct VehicleView
    {
        bool known = false;
        bool chosen = false; // the mouse turned the camera on this ride; until then it is the game's
        float heading = 0.0f; // of the game's camera: radians, clockwise seen from above, as the offset
        float at[2] = {};
        float hold = 1.0f;    // share of the game camera's turning taken off again
        float speed = 0.0f;   // of the drift back, radians a second
        float rested = 0.0f;  // seconds since the mouse moved
        std::chrono::steady_clock::time_point when{};

        void mouseMoved()
        {
            chosen = true;
            hold = 1.0f;
            speed = rested = 0.0f;
        }
        void restart()
        {
            chosen = false;
            hold = 1.0f;
            speed = 0.0f;
        }
        // front, source: the game's own camera, before the offset; pivot: the vehicle.
        void update(const float *front, const float *source, const float *pivot, bool sideView, float &yaw, float &pitch)
        {
            const float now = std::atan2(front[0], front[1]);
            if (!std::isfinite(now + source[0] + source[1] + pivot[0] + pivot[1]))
                return;
            const float turned = std::remainder(now - heading, 6.2831853f);
            const float dx = pivot[0] - at[0], dy = pivot[1] - at[1];
            const float travelled = std::sqrt(dx * dx + dy * dy);
            // In seconds: the games update 30 or 60 times a second (settings).
            const auto clock = std::chrono::steady_clock::now();
            const float step = std::clamp(std::chrono::duration<float>(clock - when).count(), 0.004f, 0.1f);
            when = clock;
            rested = sideView ? 0.0f : rested + step;
            const bool steady = known;
            known = true;
            heading = now;
            at[0] = pivot[0];
            at[1] = pivot[1];
            const int mode = vehicleCameraMode();
            // A jump (looking behind, a cut, a respawn) is the game's to show.
            if (!steady || !chosen || sideView || (mode != kCameraNatural && mode != kCameraKeepsDirection) ||
                std::fabs(turned) > 0.5f || travelled > 8.0f)
                return;
            yaw = std::remainder(yaw - turned * hold, 6.2831853f);
            if (mode != kCameraNatural || rested < 1.0f || travelled < 0.005f)
                return;
            // Towed: the sideways part of the way travelled, seen from the
            // camera, turns it by that over its distance; a little more pulls
            // it towards the direction of travel. Eased in and limited.
            const float away = std::fabs(yaw);
            const float cx = source[0] - pivot[0], cy = source[1] - pivot[1];
            const float distance = std::max(3.0f, std::sqrt(cx * cx + cy * cy));
            const float sideways = travelled * (away < 1.5707963f ? std::sin(away) : 1.0f);
            const float pull = std::min(away * std::min(1.0f, 0.075f * sideways), 2.5f * step);
            const float wanted = std::min((sideways / distance + pull) / step, 10.0f);
            speed = wanted + (speed - wanted) * std::exp(-8.0f * step);
            yaw -= std::copysign(std::min(speed * step, away), yaw);
            pitch -= pitch * std::min(1.0f, travelled / distance);
            // Meanwhile the game's camera takes over again.
            hold = std::max(0.0f, hold - step / 1.5f);
            if (hold == 0.0f && std::fabs(yaw) < 0.004f && std::fabs(pitch) < 0.004f)
            {
                yaw = pitch = 0.0f;
                restart();
            }
        }
    };

    // Emergency vehicles and the like have no radio (the game's own list,
    // 0x18BA10): silence there, no Custom Soundtracks either.
    bool vcsVehicleHasRadio(const uint8_t *rdram, uint32_t vehicle)
    {
        int16_t model = 0;
        std::memcpy(&model, rdram + vehicle + 0x56u, 2);
        for (const int16_t without : {-992, 191, 193, 194, 207, 219, 227, 234, 261, 275, 279})
            if (model == without)
                return false;
        return true;
    }

    // Helicopters and planes turn with the look buttons; the fire truck and
    // the Rhino have guns of their own. Vehicle: model info +0x160 (kind flags
    // at +0xD0, as 0x3E6938 reads them), model number +0x56.
    bool vcsVehicleHasSideViews(const uint8_t *rdram, uint32_t vehicle)
    {
        uint32_t info = 0u, flags = 0u;
        if (vehicle == 0u)
            return false;
        std::memcpy(&info, rdram + vehicle + 0x160u, 4);
        if (info < 0x00100000u || info > PS2_RAM_SIZE - 0xD4u)
            return false;
        std::memcpy(&flags, rdram + info + 0xD0u, 4);
        return (flags & 0x06000000u) == 0u;
    }

    bool vcsVehicleHasOwnGun(const uint8_t *rdram, uint32_t vehicle)
    {
        int16_t model = 0;
        std::memcpy(&model, rdram + vehicle + 0x56u, 2);
        return model == 194 || model == 246; // fire truck, Rhino
    }

    bool vcsPlayerInVehicle(const uint8_t *rdram)
    {
        return findPlayerVehicle(rdram) != 0u;
    }

    // The forklift: its forks move with the D-pad only (0x28557C, model +0x56).
    bool vcsPlayerInForklift(const uint8_t *rdram)
    {
        const uint32_t vehicle = findPlayerVehicle(rdram);
        uint16_t model = 0u;
        if (vehicle != 0u)
            std::memcpy(&model, rdram + vehicle + 0x56u, sizeof(model));
        return model == 251u;
    }

    // Whether the game's pause menu / map is open. 0x004CD2AC is the pause
    // menu flag the game's own pause handlers set on START and clear when the
    // menu closes (the Custom Soundtracks query reads it the same way).
    bool vcsPauseMenuOpen(const uint8_t *rdram)
    {
        return rdram != nullptr && rdram[0x004CD2ACu] != 0u;
    }

    void vcsCaptureRadioIcons(const uint8_t *rdram); // radio wheel icons (below)

    // Whether a cutscene is playing. Found by RAM-diffing F8 dumps taken
    // during cutscenes (B/C) and in gameplay (A/D): the flag is 1 in the
    // cutscene dumps and 0 in the gameplay ones. The opening logos and
    // credits are FMV movies rather than in-engine cutscenes, so a recently
    // served movie picture counts too. PS2X_CUTSCENE_FLAG=<hex> overrides
    // the address for testing (read as a 32-bit word).
    bool vcsInCutscene(const uint8_t *rdram)
    {
        if (ps2_stubs::isMpegMovieActive(g_ps2PresentedFrameCounter.load(std::memory_order_relaxed)))
            return true;
        static const uint32_t s_flag = []()
        {
            if (const char *env = std::getenv("PS2X_CUTSCENE_FLAG"))
                return static_cast<uint32_t>(std::strtoul(env, nullptr, 16));
            return 0x006F4D14u;
        }();
        if (rdram == nullptr || static_cast<size_t>(s_flag) + 4u > PS2_RAM_SIZE)
            return false;
        uint32_t value = 0;
        std::memcpy(&value, rdram + s_flag, 4);
        return value != 0u;
    }

    // Free aim applies on foot with a gun. The current weapon slot is the
    // signed byte at ped+0x789 (weapons at ped+0x574, 0x1C each, type at +4).
    // Slots 3-7: handgun, shotgun, SMG, assault rifle, heavy. The sniper rifles
    // (slot 8, types 30 and 31) and the rocket launcher (32) keep their own
    // sights, and melee / thrown keep the lock-on.
    bool vcsFreeAimWeapon(const uint8_t *rdram)
    {
        if (rdram == nullptr || vcsPlayerInVehicle(rdram) || vcsInCutscene(rdram))
            return false;
        const uint32_t ped = vcsPlayerPed(rdram);
        if (ped == 0u)
            return false;
        const int slot = static_cast<int8_t>(rdram[ped + 0x789u]);
        if (slot < 3 || slot > 7)
            return false;
        uint32_t type = 0;
        std::memcpy(&type, rdram + ped + 0x574u + static_cast<uint32_t>(slot) * 0x1Cu + 4u, 4);
        return type != 0u && type != 32u;
    }

    // The current in-vehicle radio station: 0..8 = the nine real stations,
    // 9 = the game's silent "Radio Off" slot. The station field is at +0x2BA
    // of the audio/vehicle entity (not byte 0x4E4755, which is overloaded with
    // radio *modes* 9..30). FUN_0018aad8 (every frame, a1 = that entity) keeps
    // the field; FUN_0018b8d8 (on each L1/R1 change) applies and wraps it.
    // 0xFF = not set yet.
    std::atomic<uint32_t> g_vcsRadioStation{0xFFu};
    // True when the player is on the injected "Custom Soundtracks" stop. The
    // game has no spare station value (its field is clamped to 0..8 + 9), so
    // the custom stop and Radio Off share value 9 and this flag says which one
    // is selected. The music folder plays while it is set (in a vehicle).
    std::atomic<bool> g_vcsCustomStation{false};
    // True while the plain "Radio Off" stop is selected (the custom stop and off
    // share the silent slot, so they need separate flags for the pop-up names).
    std::atomic<bool> g_vcsOffStation{false};
    // Radio wheel: the station chosen (0..9; 9, the silent slot, is Custom
    // Soundtracks), applied by vcsWheelStationChange on the L1 press the
    // wheel then plays; -1 = none.
    std::atomic<int> g_vcsWheelTarget{-1};
    PS2Runtime::RecompiledFunction g_vcsOrigRadioUpdate = nullptr;     // FUN_0018aad8
    PS2Runtime::RecompiledFunction g_vcsOrigRadioStationGet = nullptr; // FUN_0018b8d8
    PS2Runtime::RecompiledFunction g_vcsFnRadioEntity = nullptr;       // FUN_1B5768(0x514A90)

    // The station pop-up draws the GXT name of the current station slot. The
    // custom stop and Radio Off share slot 9, so both would read "Radio Off";
    // rename that string in guest RAM while the custom stop is active and put it
    // back for Radio Off. The GXT is loaded lazily, so rescan until it is found.
    uint32_t vcsRadioOffNameAddr(uint8_t *rdram)
    {
        static uint32_t s_addr = 0;
        if (s_addr != 0u)
            return s_addr;
        const char needle[] = "Radio Off";
        uint8_t pat[sizeof(needle) * 2] = {};
        for (size_t i = 0; i + 1 < sizeof(needle); ++i)
            pat[i * 2] = static_cast<uint8_t>(needle[i]);
        for (uint32_t a = 0x00100000u; a + sizeof(pat) < PS2_GUEST_RAM_SIZE; ++a)
        {
            if (std::memcmp(rdram + a, pat, sizeof(pat)) == 0)
            {
                s_addr = a;
                break;
            }
        }
        return s_addr;
    }

    // While one of our stops is selected (the custom stop or Radio Off - they
    // share the silent slot), blank every *other* station's GXT name and give the
    // silent slot our own name. The pop-up reads the name live, so while the
    // engine has not retuned yet it draws nothing instead of the previous
    // station's name. Everything is restored for a normal station.
    struct VcsStationNames
    {
        uint32_t addr[10]{};      // 0..8 by FEA_FM0..8, 9 = the "Radio Off" string
        uint16_t firstChar[10]{}; // saved first UTF-16 char of each name
        uint16_t offName[20]{};   // slot 9's original name ("Radio Off")
        bool found = false;
        int applied = -1;         // 0 = normal, 1 = custom, 2 = Radio Off
    };
    VcsStationNames g_vcsStationNames;

    void vcsFindStationNames(uint8_t *rdram)
    {
        if (g_vcsStationNames.found)
            return;
        // The loaded GXT keeps its key table as {char[8] key, uint32 text offset}.
        for (uint32_t a = 0x00100000u; a + 12u < PS2_GUEST_RAM_SIZE; ++a)
        {
            if (std::memcmp(rdram + a, "FEA_FM", 6u) != 0)
                continue;
            const int idx = static_cast<int>(rdram[a + 6u]) - '0';
            if (idx < 0 || idx > 8 || rdram[a + 7u] != 0u)
                continue;
            uint32_t p = 0;
            std::memcpy(&p, rdram + a + 8u, sizeof(p));
            if (p >= 0x00100000u && p + 4u < PS2_RAM_SIZE)
                g_vcsStationNames.addr[idx] = p;
        }
        const uint32_t off = vcsRadioOffNameAddr(rdram);
        g_vcsStationNames.addr[9] = off;
        bool ok = off != 0u;
        for (int i = 0; i < 9; ++i)
            ok = ok && g_vcsStationNames.addr[i] != 0u;
        if (!ok)
        {
            if (std::getenv("PS2X_RADIO_TRACE") != nullptr)
                std::cerr << "[radio] station names: not found" << std::endl;
            return;
        }
        if (std::getenv("PS2X_RADIO_TRACE") != nullptr)
            std::cerr << "[radio] station names found" << std::endl;
        for (int i = 0; i < 10; ++i)
            std::memcpy(&g_vcsStationNames.firstChar[i], rdram + g_vcsStationNames.addr[i], sizeof(uint16_t));
        std::memcpy(g_vcsStationNames.offName, rdram + off, sizeof(g_vcsStationNames.offName));
        g_vcsStationNames.found = true;
    }

    // The silent slot IS our Custom Soundtracks station, so its GXT name is
    // "Custom" - except while the runtime's radio is switched off, when it is the
    // original "Radio Off" (the re-tune to the silent slot then shows the proper
    // name instead of the custom one). Writing the same text every frame means
    // the game's station pop-up can never pick up a stale name.
    void vcsKeepCustomName(uint8_t *rdram)
    {
        // The station names (and the "Radio Off" string) come from the GXT,
        // which loads late: looking for them is a full RAM pass, so do that at
        // most once every 60 frames until they turn up instead of every frame.
        if (!g_vcsStationNames.found)
        {
            static int s_searchCooldown = 0;
            if (s_searchCooldown-- > 0)
                return;
            s_searchCooldown = 60;
            vcsFindStationNames(rdram);
            if (!g_vcsStationNames.found)
                return;
        }
        static const uint16_t kCustom[10] = {'C', 'u', 's', 't', 'o', 'm', 0, 0, 0, 0};
        static const uint16_t kOff[10] = {'R', 'a', 'd', 'i', 'o', ' ', 'O', 'f', 'f', 0};
        const uint16_t *want = ps2MusicStationRadioOff() ? kOff : kCustom;
        uint16_t cur[10];
        std::memcpy(cur, rdram + g_vcsStationNames.addr[9], sizeof(cur));
        if (std::memcmp(cur, want, sizeof(cur)) != 0)
        {
            std::memcpy(rdram + g_vcsStationNames.addr[9], want, sizeof(cur));
            if (std::getenv("PS2X_RADIO_TRACE") != nullptr)
                std::cerr << "[radio] silent slot named " << (want == kOff ? "Radio Off" : "Custom") << std::endl;
        }
    }

    // ------------------------------------------------------ button-name text
    // The loaded GXT also carries button names as text: menu legends like
    // "L1 - Warp Player To Site", "CROSS - Complete Config" and "(L1+R1)".
    // The per-device prompt set rewrites those words (the HUD prompts use the
    // texture glyphs; L1/R1/L2/R2 only exist as text). Every rewrite is
    // same-length-or-shorter and rebuilt from a cached original string, so
    // switching sets - or back to Original - is idempotent.
    enum VcsButtonToken
    {
        VcsBtnL1, VcsBtnR1, VcsBtnL2, VcsBtnR2, VcsBtnL3, VcsBtnR3,
        VcsBtnCross, VcsBtnCircle, VcsBtnSquare, VcsBtnTriangle, VcsBtnSelect, VcsBtnStart,
        VcsBtnTokenCount
    };
    const char *const kButtonTokens[VcsBtnTokenCount] = {"L1", "R1", "L2", "R2", "L3", "R3",
                                                         "CROSS", "CIRCLE", "SQUARE", "TRIANGLE", "SELECT", "START"};

    // Host-button names per prompt set (host enum order: A, B, X, Y, LB, RB,
    // LT, RT, LS, RS, View, Menu, D-pad...). The gamepad sets rename the face
    // buttons positionally; the PlayStation sets keep the game's own PS2
    // vocabulary (classic mappings leave their text unchanged).
    const char *const kHostLabelsXbox[ps2controls::kHostButtonCount] = {
        "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "LS", "RS", "VIEW", "MENU",
        "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right"};
    // Steam Controller and Steam Deck.
    const char *const kHostLabelsSteam[ps2controls::kHostButtonCount] = {
        "A", "B", "X", "Y", "L1", "R1", "L2", "R2", "L3", "R3", "VIEW", "MENU",
        "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right"};
    const char *const kHostLabelsSwitch[ps2controls::kHostButtonCount] = {
        "B", "A", "Y", "X", "L", "R", "ZL", "ZR", "LS", "RS", "MINUS", "PLUS",
        "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right"};
    const char *const kHostLabelsPs[ps2controls::kHostButtonCount] = {
        "CROSS", "CIRCLE", "SQUARE", "TRIANGLE", "L1", "R1", "L2", "R2", "L3", "R3", "SELECT", "START",
        "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right"};

    // VcsButtonToken -> PS2 pad button index (ps2controls order).
    const int kVcsTokenPs2[VcsBtnTokenCount] = {10, 11, 8, 9, 1, 2, 14, 13, 15, 12, 0, 3};

    // Keyboard: the action that best represents `ps2Button` for prompt text.
    // The button-name strings live in menus, so menu actions come first; the
    // rest follows the current pad context (on foot / in a vehicle).
    int vcsKeyboardAction(int ps2Button)
    {
        namespace pc = ps2controls;
        // In the game's menus the keyboard uses the fixed menu actions: accept
        // is Enter, back is Esc (the pad sends Cross / Triangle), and the D-pad
        // tokens are WASD; on the map Cross is the legend's key.
        if (pc::currentContext() == pc::Menus)
        {
            switch (ps2Button)
            {
            case 14: return ps2MapOpen() ? pc::mapLegendPrompt() : pc::MenuAccept; // Cross
            case 13:
            case 12: return pc::MenuBack; // Circle / Triangle
            case 15: return pc::MapTarget; // Square: Target On/Off on the map
            case 4: return pc::MenuUp;
            case 6: return pc::MenuDown;
            case 7: return pc::MenuLeft;
            case 5: return pc::MenuRight;
            case 10:
            case 11: return pc::kNone; // the wheel zooms the map; no key label
            default: break;
            }
        }
        const bool driving = pc::currentContext() == pc::InVehicle;
        switch (ps2Button)
        {
        case 14: return pc::MenuAccept; // Cross
        case 13: return pc::Fire; // Circle
        case 15: return driving ? pc::MoveBackward : pc::Jump; // Square
        case 12: return pc::EnterVehicle; // Triangle
        case 10: return driving ? pc::Radio : pc::Interact; // L1
        case 1: return driving ? pc::Horn : pc::kNone; // L3
        case 11: return driving ? pc::Handbrake : pc::Aim; // R1
        case 8: return driving ? pc::LookLeft : pc::NextWeapon; // L2
        case 9: return driving ? pc::LookRight : pc::NextWeapon; // R2
        case 2: return driving ? pc::SideMission : pc::LookBehind; // R3
        case 0: return pc::CameraMode; // Select
        default: return pc::kNone; // Start
        }
    }

    // The text a token site should show for the current prompt set and
    // bindings. Empty = leave the game's own text alone.
    std::string vcsButtonLabel(int token)
    {
        namespace pc = ps2controls;
        const std::string set = ps2CurrentPromptSet();
        if (set.empty())
            return {};
        const int ps2 = kVcsTokenPs2[token];
        if (set == "keyboard")
        {
            const int action = vcsKeyboardAction(ps2);
            if (action >= 0)
            {
                const auto &keys = ps2HostSettings().keys[action];
                if (std::string s = pc::promptBindingName(keys[0]); !s.empty())
                    return s;
                if (std::string s = pc::promptBindingName(keys[1]); !s.empty())
                    return s;
            }
            return {};
        }
        const int host = pc::hostButtonForPs2(ps2, pc::currentContext());
        if (host == pc::kNone)
            return {};
        if (set == "xbox")
            return kHostLabelsXbox[host];
        if (set == "steam")
            return kHostLabelsSteam[host];
        if (set == "switch")
            return kHostLabelsSwitch[host];
        return kHostLabelsPs[host]; // dualsense / dualshock
    }

    // Changes to the keyboard bindings, gamepad map or pad context invalidate
    // the applied text (the owner asked for prompts that always match).
    uint64_t vcsMappingSignature()
    {
        const PS2HostSettings &s = ps2HostSettings();
        uint64_t h = 1469598103934665603ull;
        auto mix = [&h](int v)
        {
            h ^= static_cast<uint64_t>(static_cast<uint32_t>(v));
            h *= 1099511628211ull;
        };
        for (int a = 0; a < ps2controls::kActionCount; ++a)
        {
            mix(s.keys[a][0]);
            mix(s.keys[a][1]);
        }
        for (int c = 0; c < ps2controls::kContextCount; ++c)
            for (int b = 0; b < ps2controls::kHostButtonCount; ++b)
                mix(s.gamepadMap[c][b]);
        mix(static_cast<int>(s.gamepadLayout));
        mix(ps2controls::currentContext());
        mix(ps2MapOpen());
        return h;
    }

} // namespace

// The button named in a help text. The texts refer to actions ("hold
// ~k~ ~VELL~"), and the GXT entry "C<control setup><action>" names the button:
// "L2 button", or one of the pad symbols ("~X~", which the prompt art draws).
// `set` is the prompt set, `context` where the player is now.
std::string ps2_game_overrides::detail::helpButtonText(const std::string &entry, const std::string &original,
                                                       const std::string &set, int context,
                                                       std::string (*picture)(int slot))
{
    namespace pc = ps2controls;
    if (set.empty() || entry.size() < 3u || original.empty() || original[0] == '~')
        return original;
    const std::string action = entry.substr(2);
    const auto pictureOf = [&](int wanted)
    {
        const int slot = picture != nullptr ? ps2PromptHelpSlot(set, wanted) : -1;
        return slot >= 0 ? picture(slot) : std::string();
    };
    if (set == "keyboard")
    {
        // Vice City Stories has other languages: there only keys, no words.
        const bool english = original.find(" button") != std::string::npos || original.find("stick") != std::string::npos;
        const auto key = [&](int id)
        {
            const auto &keys = ps2HostSettings().keys[id];
            const std::string first = pc::promptBindingName(keys[0]);
            const std::string name = first.empty() ? pc::promptBindingName(keys[1]) : first;
            const std::string drawn = name.empty() ? std::string() : pictureOf(id);
            return drawn.empty() ? name : drawn;
        };
        const auto both = [&](int a, int b)
        {
            const std::string one = key(a), two = key(b);
            return one.empty() || two.empty() ? std::string() : one + (english ? " and " : " / ") + two;
        };
        const auto words = [&](const char *text) { return english ? std::string(text) : std::string(); };
        const bool driving = context == pc::InVehicle;
        std::string text;
        if (action == "PDLOO" || action == "VEWEA")
            text = words("the mouse");
        else if (action == "FREE2")
            text = words("mouse"); // "then use the ..."
        else if (action == "PDCWE" || action == "PDCTL")
            text = key(pc::NextWeapon).empty() || !english ? words("the mouse wheel") : "the mouse wheel or " + key(pc::NextWeapon);
        else if (action == "VESTR" || action == "AMMOV" || action == "HEPI" || action == "DOSLR")
            text = both(pc::MoveLeft, pc::MoveRight);
        else if (action == "HERO")
            text = both(pc::LookLeft, pc::LookRight);
        else if (action == "DOARM")
            text = both(driving ? pc::Radio : pc::Interact, driving ? pc::Handbrake : pc::Aim);
        else if (action == "DOSUD")
            text = driving ? both(pc::VehicleLeanForward, pc::VehicleLeanBack) : both(pc::MoveForward, pc::MoveBackward);
        else if (action == "SWIMD")
        {
            for (const int id : {pc::MoveForward, pc::MoveLeft, pc::MoveBackward, pc::MoveRight})
                text += (text.empty() ? "" : " ") + key(id);
        }
        else if (action == "VEWEI")
            text = both(pc::VehicleLeanBack, pc::VehicleLeanForward);
        else
        {
            static const std::pair<const char *, int> kKeys[] = {
                {"VELL", pc::LookLeft}, {"VELR", pc::LookRight}, {"VELB", pc::LookBehind}, {"PDBAK", pc::LookBehind},
                {"VEHN", pc::Horn}, {"VECRS", pc::Radio}, {"TGSUB", pc::SideMission}, {"VEHB", pc::Handbrake},
                {"VEACC", pc::MoveForward}, {"VEBRK", pc::MoveBackward}, {"VEWEP", pc::Fire}, {"PDFW", pc::Fire},
                {"PDLT", pc::Aim}, {"PUCF", pc::Interact}, {"CVEIW", pc::CameraMode}, {"VEEE", pc::EnterVehicle},
                {"AMLEF", pc::MoveLeft}, {"AMRIG", pc::MoveRight}, {"PUTE", pc::Aim}, {"TAXJU", pc::Horn},
                {"FLUP", pc::ForkUp}, {"FLDN", pc::ForkDown}};
            if (action == "ANS") // L1, wherever the player is
                text = key(driving ? pc::Radio : pc::Interact);
            for (const auto &[name, id] : kKeys)
                if (action == name)
                    text = key(id);
        }
        return text.empty() ? original : text;
    }
    // The forklift's forks: the right stick, or in the Classic layout the D-pad.
    if (action == "FLUP" || action == "FLDN")
    {
        const bool up = action == "FLUP";
        if (ps2HostSettings().gamepadLayout == pc::GamepadLayout::Classic)
        {
            const std::string drawn = pictureOf(up ? pc::PadUp : pc::PadDown);
            return drawn.empty() ? original : drawn;
        }
        const std::string drawn = pictureOf(up ? kPs2StickRightUp : kPs2StickRightDown);
        if (!drawn.empty())
            return drawn;
        return original.find(" button") == std::string::npos ? original
               : up                                          ? "right analog stick up"
                                                             : "right analog stick down";
    }
    // Controllers: the same words with this controller's names, where the
    // action is used: "VE..." in vehicles.
    if (action != "TGSUB" && action != "ANS" && action != "VEEE")
        context = action.rfind("VE", 0) == 0 || action == "HERO" || action == "TAXJU" ? pc::InVehicle : pc::OnFoot;
    const char *const *labels = set == "xbox"     ? kHostLabelsXbox
                                : set == "steam"  ? kHostLabelsSteam
                                : set == "switch" ? kHostLabelsSwitch
                                                  : kHostLabelsPs;
    // Moving a stick, in the languages of the discs (Latin-1), the longest
    // first. (Clicking one is "L3 button", below.)
    static const std::pair<const char *, int> kSticks[] = {
        {"left analog stick left and right", kPs2StickLeftSides},
        {"left analog stick up and down", kPs2StickLeftUpDown},
        {"left analog stick", kPs2StickLeft},
        {"right analog stick", kPs2StickRight},
        {"analog stick", kPs2StickLeft},
        {"dem Linken Analog-Stick links und rechts", kPs2StickLeftSides},
        {"Linkem Analog-Stick links und rechts", kPs2StickLeftSides},
        {"Linker Analog-Stick links und rechts", kPs2StickLeftSides},
        {"Linkem Analog-Stick oben und unten", kPs2StickLeftUpDown},
        {"Linker Analog-Stick oben und unten", kPs2StickLeftUpDown},
        {"dem Linken Analog-Stick", kPs2StickLeft},
        {"den Linken Analog-Stick", kPs2StickLeft},
        {"Linker Analog-Stick", kPs2StickLeft},
        {"den Rechten Analog-Stick", kPs2StickRight},
        {"Rechter Analog-Stick", kPs2StickRight},
        {"das Analog-Pad", kPs2StickLeft},
        {"Analog-Pad", kPs2StickLeft},
        {"joystick analogique gauche \xe0 gauche et \xe0 droite", kPs2StickLeftSides},
        {"joystick analogique gauche en haut et en bas", kPs2StickLeftUpDown},
        {"joystick analogique gauche", kPs2StickLeft},
        {"joystick analogique droit", kPs2StickRight},
        {"pad analogique", kPs2StickLeft},
        {"el joystick anal\xf3gico izquierdo a la izquierda y a la derecha", kPs2StickLeftSides},
        {"el joystick anal\xf3gico izquierdo arriba y abajo", kPs2StickLeftUpDown},
        {"el joystick anal\xf3gico izquierdo", kPs2StickLeft},
        {"el joystick anal\xf3gico derecho", kPs2StickRight},
        {"el pad anal\xf3gico", kPs2StickLeft},
        {"levetta analogica sinistra a sinistra e destra", kPs2StickLeftSides},
        {"levetta analogica sinistra in su e gi\xf9", kPs2StickLeftUpDown},
        {"levetta analogica sinistra", kPs2StickLeft},
        {"levetta analogica destra", kPs2StickRight},
        {"pad analogico", kPs2StickLeft}};
    std::string text;
    bool pictures = false;
    for (size_t at = 0; at < original.size();)
    {
        const auto stick = std::find_if(std::begin(kSticks), std::end(kSticks), [&](const auto &s)
                                        { return original.compare(at, std::strlen(s.first), s.first) == 0; });
        if (stick != std::end(kSticks))
        {
            // Steering is to the sides, though its text does not say so.
            const bool steer = action == "VESTR" && stick->second == kPs2StickLeft;
            const std::string drawn = pictureOf(steer ? kPs2StickLeftSides : stick->second);
            text += drawn.empty() ? std::string(stick->first) : drawn;
            at += std::strlen(stick->first);
            continue;
        }
        int found = -1;
        for (const int t : {VcsBtnL1, VcsBtnR1, VcsBtnL2, VcsBtnR2, VcsBtnL3, VcsBtnR3, VcsBtnSelect})
            if (original.compare(at, std::strlen(kButtonTokens[t]), kButtonTokens[t]) == 0)
                found = t;
        const int host = found >= 0 ? pc::hostButtonForPs2(kVcsTokenPs2[found], static_cast<pc::Context>(context)) : pc::kNone;
        const std::string word = found >= 0 ? kButtonTokens[found] : original.substr(at, 1);
        const std::string drawn = host != pc::kNone ? pictureOf(host) : std::string();
        text += !drawn.empty() ? drawn : host != pc::kNone ? labels[host] : word;
        at += word.size();
        pictures = !drawn.empty() || (pictures && found < 0);
        // A picture says it is a button.
        for (const char *button : {" buttons", " button"})
            if (pictures && original.compare(at, std::strlen(button), button) == 0)
                at += std::strlen(button);
    }
    return text;
}

namespace
{
    struct VcsButtonTextSite
    {
        uint32_t addr = 0;         // UTF-16 string start in guest RAM
        int token = 0;             // VcsButtonToken of the leading word
        int tokenLen = 0;          // original token length in UTF-16 chars
        uint16_t original[96]{};   // the original string (bounded)
        int originalLen = 0;       // chars before the original NUL
    };
    std::vector<VcsButtonTextSite> g_vcsButtonSites;
    std::unordered_set<uint32_t> g_vcsButtonAddrs;
    // Strings that embed the PS2 face-button symbols as text tokens ("Hold
    // ~X~ to display the map options."). The tokens render as font glyphs, so
    // console sets need no rewrite; the keyboard set gets the bound key names
    // because one keycap cannot stand for the menu meaning (ENTER, not W).
    struct VcsMenuPromptSite
    {
        uint32_t addr = 0;
        std::string original;
        std::string written; // what we made of it, if anything
        int kind = 0; // 0 = a "~X~" symbol string, 1 = the map zoom pair
    };
    std::vector<VcsMenuPromptSite> g_vcsMenuPromptSites;
    std::unordered_set<uint32_t> g_vcsMenuPromptAddrs;
    std::string g_vcsButtonAppliedSet = "<init>";
    size_t g_vcsButtonAppliedCount = 0;
    size_t g_vcsMenuPromptAppliedCount = 0;
    uint64_t g_vcsMappingAppliedSig = 0;
    bool g_vcsButtonLogged = false;

    inline uint16_t vcsUtf16At(const uint8_t *rdram, uint32_t a)
    {
        return static_cast<uint16_t>(rdram[a] | (rdram[a + 1] << 8));
    }

    // A '~X~' / '~O~' token at `tokenAddr`: cache the whole containing string
    // once (the scanner visits every offset, so embedded tokens are seen too).
    void vcsTryMenuPromptSite(const uint8_t *rdram, uint32_t tokenAddr)
    {
        if (tokenAddr < 0x00100002u)
            return;
        const uint16_t sym = vcsUtf16At(rdram, tokenAddr + 2u);
        if (vcsUtf16At(rdram, tokenAddr + 4u) != '~' || (sym != 'X' && sym != 'O'))
            return;
        const uint16_t before = vcsUtf16At(rdram, tokenAddr - 2u);
        const uint16_t after = vcsUtf16At(rdram, tokenAddr + 6u);
        const bool okBefore = before == 0u || before == ' ' || before == '(';
        const bool okAfter = after == 0u || after == ' ' || after == '.' || after == ')' || after == ',' ||
                             after == '!' || after == '+' || after == '?';
        if (!okBefore || !okAfter)
            return;
        uint32_t start = tokenAddr;
        for (int back = 0; back < 160 && vcsUtf16At(rdram, start - 2u) != 0u; ++back)
            start -= 2u;
        if (start < 0x00100000u)
            return;
        if (!g_vcsMenuPromptAddrs.insert(start).second || g_vcsMenuPromptSites.size() >= 192u)
            return;
        VcsMenuPromptSite site;
        site.addr = start;
        for (int i = 0; i < 160; ++i)
        {
            const uint16_t c = vcsUtf16At(rdram, start + static_cast<uint32_t>(i) * 2u);
            if (c == 0u)
                break;
            site.original.push_back(static_cast<char>(c < 256u ? c : '?'));
        }
        if (site.original.size() >= 160u || (site.original.find("~X~") == std::string::npos &&
                                             site.original.find("~O~") == std::string::npos))
            return;
        g_vcsMenuPromptSites.push_back(std::move(site));
    }

    // Help texts with the player's own keys or buttons: the GXT entries that
    // name them point at texts of ours, as in gxtRename. The game copies the
    // name into a message when it shows it. Both games keep them the same way.
    std::string vcsHelpPicture(int slot);
    constexpr uint32_t kHelpTextStart = 0x000FF000u, kHelpTextEnd = 0x000FFE00u;
    // The strings the entries came with, for vcsFindButtonText to leave alone.
    std::unordered_set<uint32_t> g_helpTextStrings;

    void storiesHelpButtonsFrame(uint8_t *rdram, std::string (*picture)(int slot))
    {
        struct Entry
        {
            uint32_t at, text; // the GXT entry; what we made it point to
            std::string key, original;
        };
        static std::vector<Entry> s_entries;
        static std::string s_set;
        static uint64_t s_signature = 0;
        static int s_cooldown = 0;
        const auto isKey = [rdram](uint32_t at, const char *key)
        { return std::strncmp(reinterpret_cast<const char *>(rdram + at + 4u), key, 8u) == 0; };
        if (!s_entries.empty() && (!isKey(s_entries[0].at, s_entries[0].key.c_str()) ||
                                   vcsRead32(rdram, s_entries[0].at) != s_entries[0].text))
        {
            s_entries.clear(); // loaded again
            g_helpTextStrings.clear();
            s_cooldown = 0;
        }
        if (s_entries.empty())
        {
            if (s_cooldown-- > 0)
                return;
            s_cooldown = 60;
            uint32_t at = 0x00100000u;
            while (at + 24u < PS2_GUEST_RAM_SIZE &&
                   !(rdram[at + 4u] == 'C' && isKey(at, "C0AMBUY") && isKey(at + 12u, "C0AMEXI")))
                at += 4u;
            for (; at + 24u < PS2_GUEST_RAM_SIZE && rdram[at + 4u] == 'C' && rdram[at + 5u] >= '0' && rdram[at + 5u] <= '3'; at += 12u)
            {
                Entry entry{at, vcsRead32(rdram, at), {}, {}};
                for (uint32_t i = 0; i < 8u && rdram[at + 4u + i] != 0u; ++i)
                    entry.key.push_back(static_cast<char>(rdram[at + 4u + i]));
                if (entry.text < 0x00100000u || entry.text + 256u > PS2_RAM_SIZE)
                    continue;
                for (uint32_t i = 0; i < 100u; ++i)
                {
                    const uint16_t c = vcsUtf16At(rdram, entry.text + i * 2u);
                    if (c == 0u)
                        break;
                    entry.original.push_back(static_cast<char>(c < 256u ? c : '?'));
                }
                if (!entry.original.empty() && entry.original[0] != '~') // the symbols are pictures
                {
                    for (uint32_t i = 0; i < entry.original.size(); ++i)
                        g_helpTextStrings.insert(entry.text + i * 2u);
                    s_entries.push_back(std::move(entry));
                }
            }
            if (s_entries.empty())
                return;
            s_set = "<none>";
        }
        const std::string set = ps2CurrentPromptSet();
        // Written out until the pictures are in the font.
        const uint64_t signature = vcsMappingSignature() * 4u + static_cast<uint64_t>(ps2PromptHelpDrawn());
        if (set == s_set && signature == s_signature)
            return;
        s_set = set;
        s_signature = signature;
        // Below the pause menu's texts, equal ones once.
        uint32_t next = kHelpTextStart;
        std::vector<std::pair<std::string, uint32_t>> written;
        const bool trace = std::getenv("PS2X_PROMPT_TRACE") != nullptr;
        for (Entry &entry : s_entries)
        {
            std::string text =
                ps2_game_overrides::detail::helpButtonText(entry.key, entry.original, set, ps2controls::currentContext(), picture);
            if (picture == &vcsHelpPicture && text == "the mouse" && entry.key.ends_with("PDLOO"))
                text = "mouse"; // its text there: "Use the ..."
            auto same = std::find_if(written.begin(), written.end(), [&](const auto &w) { return w.first == text; });
            if (same == written.end())
            {
                const uint32_t bytes = (static_cast<uint32_t>(text.size()) * 2u + 2u + 3u) & ~3u;
                if (next + bytes > kHelpTextEnd)
                    break;
                for (size_t i = 0; i <= text.size(); ++i)
                {
                    rdram[next + i * 2u] = i < text.size() ? static_cast<uint8_t>(text[i]) : 0u;
                    rdram[next + i * 2u + 1u] = 0u;
                }
                same = written.emplace(written.end(), text, next);
                next += bytes;
            }
            entry.text = same->second;
            std::memcpy(rdram + entry.at, &entry.text, 4);
            if (trace && entry.key[1] == '0')
                std::cerr << "[prompts] " << entry.key << ": " << entry.original << " -> " << text << std::endl;
        }
        if (trace)
            std::cerr << "[prompts] help texts: " << s_entries.size() << " names, set " << set << ", " << next - kHelpTextStart << " bytes" << std::endl;
    }

    // Vice City Stories draws "~X~" from a table of symbols in the font. "~A~",
    // "~B~", ... (which no text uses) are the pictures in the font's free cells:
    // the lookup (0x3E5E58, a0 = font, a1 = the letter) finds a copy of the
    // cross's record with that cell's place. A record is seven halfwords: the
    // letter at +8, the place in the 256 x 256 atlas at +10 and +12.
    constexpr uint32_t kVcsHelpSymbols = kHelpTextEnd; // one record per cell, below the pause menu's texts
    PS2Runtime::RecompiledFunction g_vcsOrigFindSymbol = nullptr;
    PS2Runtime::RecompiledFunction g_vcsOrigDrawSymbol = nullptr;
    int g_vcsDrawnPicture = -1; // the cell the next lookup of the cross is for

    std::string vcsHelpPicture(int slot)
    {
        return std::string("~") + static_cast<char>(slot < 14 ? 'A' + slot : 'P' + slot - 14) + "~"; // "~O~" is the circle
    }
    constexpr uint32_t kVcsHelpPictures = 16u;
    uint32_t vcsPictureSlot(uint32_t letter)
    {
        return letter >= 'A' && letter <= 'N' ? letter - 'A' : letter == 'P' || letter == 'Q' ? letter - 'P' + 14u : ~0u;
    }

    void vcsFindSymbol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        size_t cells = 0;
        const Ps2PromptSheetCell *cell = ps2PromptHelpCells(cells);
        const uint32_t letter = getRegU32(ctx, 5) & 0xFFFFu;
        const int drawn = std::exchange(g_vcsDrawnPicture, -1);
        const uint32_t slot = letter == 'X' && drawn >= 0 ? static_cast<uint32_t>(drawn) : vcsPictureSlot(letter);
        const uint32_t font = getRegU32(ctx, 4) & PS2_RAM_MASK;
        if (slot < std::min<size_t>(cells, kVcsHelpPictures) && font + 16u < PS2_RAM_SIZE)
        {
            const uint32_t count = vcsUtf16At(rdram, font + 2u);
            const uint32_t table = vcsRead32(rdram, font + 12u) & PS2_RAM_MASK;
            for (uint32_t i = 0; i < count && table + i * 14u + 14u < PS2_RAM_SIZE; ++i)
            {
                uint16_t record[7];
                std::memcpy(record, rdram + table + i * 14u, sizeof(record));
                if (record[4] != 'X' || record[5] != 22u || record[6] != 230u)
                    continue;
                record[4] = static_cast<uint16_t>(vcsHelpPicture(static_cast<int>(slot))[1]);
                record[5] = static_cast<uint16_t>(cell[slot].x);
                record[6] = static_cast<uint16_t>(cell[slot].y);
                const uint32_t at = kVcsHelpSymbols + slot * 14u;
                std::memcpy(rdram + at, record, sizeof(record));
                setReturnU32(ctx, at);
                ctx->pc = getRegU32(ctx, 31);
                return;
            }
        }
        g_vcsOrigFindSymbol(rdram, ctx, runtime);
    }

    // Drawing (0x261AF8, a1 = the letter) enlarges only X, O, T and S by 1.33:
    // a picture is drawn as a cross whose record the lookup exchanges.
    void vcsDrawSymbol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        size_t cells = 0;
        const uint32_t slot = vcsPictureSlot(getRegU32(ctx, 5) & 0xFFFFu);
        if (ps2PromptHelpCells(cells) != nullptr && slot < std::min<size_t>(cells, kVcsHelpPictures))
        {
            g_vcsDrawnPicture = static_cast<int>(slot);
            SET_GPR_U32(ctx, 5, 'X');
        }
        g_vcsOrigDrawSymbol(rdram, ctx, runtime);
    }

    void vcsFindButtonText(const uint8_t *rdram)
    {
        // The strings load lazily, with the menus that use them (cheat menu,
        // business lists, pause pages), so this keeps looking for the whole
        // session - a full pass every 60 frames is cheap (first-char filter).
        //
        // The gate counts *frames*, not calls. This is reached from vcsFrameUpdate,
        // which hooks a game function the game calls many times per frame, so a
        // per-call countdown of 60 ran the scan every couple of frames: a full
        // 32 MB pass costs ~7.5 ms, which made this 26% of the game thread in a
        // gameplay profile - by far its largest single cost.
        static uint64_t s_nextScanFrame = 0;
        const uint64_t scanFrame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        if (scanFrame < s_nextScanFrame)
            return;
        s_nextScanFrame = scanFrame + 60;
        g_vcsButtonScans.fetch_add(1u, std::memory_order_relaxed);
        // One pass over RAM. Cheap first-char filter keeps it fast. '~' finds
        // the embedded menu tokens (~X~ / ~O~), which sit anywhere in their
        // string, so that branch walks back to the string start itself.
        // One uint16 load per step rather than two byte loads plus a shift: this
        // loop runs 16.7M times a pass, so it is the whole cost of the scan.
        const uint16_t *words = reinterpret_cast<const uint16_t *>(rdram);
        for (uint32_t a = 0x00100000u; a + 128u < PS2_GUEST_RAM_SIZE; a += 2u)
        {
            const uint16_t first = words[a >> 1];
            if (first == '~')
            {
                vcsTryMenuPromptSite(rdram, a);
                continue;
            }
            if (first != 'L' && first != 'R' && first != 'C' && first != 'S' && first != 'T')
                continue;
            int token = -1, tokenLen = 0;
            for (int t = 0; t < VcsBtnTokenCount && token < 0; ++t)
            {
                if (t == VcsBtnStart)
                    continue; // "START" is only ever a verb / menu title in the GXT
                const size_t n = std::strlen(kButtonTokens[t]);
                bool ok = true;
                for (size_t i = 0; i < n && ok; ++i)
                    ok = vcsUtf16At(rdram, a + static_cast<uint32_t>(i) * 2u) == static_cast<uint8_t>(kButtonTokens[t][i]);
                if (!ok)
                    continue;
                // A button word sits at a string start or after one of the
                // separators the game uses; it never glues to another word on
                // the right.
                const uint16_t before = vcsUtf16At(rdram, a - 2u);
                const uint16_t after = vcsUtf16At(rdram, a + static_cast<uint32_t>(n) * 2u);
                auto alnum = [](uint16_t c)
                { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
                const bool okBefore = before == 0u || before == ' ' || before == '(' || before == '+' || before == '~';
                bool okAfter = !alnum(after);
                // "SELECT" is a button only in the settings lists' literal
                // "SELECT button" ("SELECT GAME TO JOIN" is a verb).
                if (t == VcsBtnSelect)
                    okAfter = okAfter && after == ' ' && vcsUtf16At(rdram, a + static_cast<uint32_t>(n + 1u) * 2u) == 'b';
                if (okBefore && okAfter)
                {
                    token = t;
                    tokenLen = static_cast<int>(n);
                }
            }
            if (token < 0 || g_helpTextStrings.count(a) != 0u) // the help texts' names: storiesHelpButtonsFrame
                continue;
            VcsButtonTextSite site;
            site.addr = a;
            site.token = token;
            site.tokenLen = tokenLen;
            int n = 0;
            while (n < 95 && vcsUtf16At(rdram, a + static_cast<uint32_t>(n) * 2u) != 0u)
            {
                site.original[n] = vcsUtf16At(rdram, a + static_cast<uint32_t>(n) * 2u);
                ++n;
            }
            if (n >= 95) // very long string: leave it alone rather than risk a tail
                continue;
            site.original[n] = 0;
            site.originalLen = n;
            if (n <= tokenLen)
                continue;
            if (!g_vcsButtonAddrs.insert(a).second)
                continue; // already collected in an earlier pass
            g_vcsButtonSites.push_back(site);
            // The map's zoom hint ("L1 and R1 buttons..."): with the keyboard
            // set the wheel is the zoom, so the whole pair collapses to one
            // prompt. Registered as a whole-string site, applied last.
            if (token == VcsBtnL1 && site.originalLen > 0)
            {
                std::string orig;
                for (int i = 0; i < site.originalLen; ++i)
                    orig.push_back(static_cast<char>(site.original[i] < 256u ? site.original[i] : '?'));
                if (orig.rfind("L1 and R1 buttons", 0) == 0 && g_vcsMenuPromptAddrs.insert(a).second &&
                    g_vcsMenuPromptSites.size() < 192u)
                {
                    VcsMenuPromptSite pair;
                    pair.addr = a;
                    pair.original = std::move(orig);
                    pair.kind = 1;
                    g_vcsMenuPromptSites.push_back(std::move(pair));
                }
            }
            if (g_vcsButtonSites.size() >= 256u)
                break;
            // Do not skip the rest of the string: a later token ("R1" in
            // "(L1+R1)") must become a site too.
        }
        if (!g_vcsButtonLogged && !g_vcsButtonSites.empty())
        {
            g_vcsButtonLogged = true;
            if (std::getenv("PS2X_PROMPT_TRACE") != nullptr)
                std::cerr << "[prompts] button-name strings: " << g_vcsButtonSites.size() << std::endl;
        }
    }

    void vcsApplyButtonText(uint8_t *rdram)
    {
        if (!g_vcsStationNames.found) // waits for the loaded GXT
            return;
        storiesHelpButtonsFrame(rdram, &vcsHelpPicture);
        vcsFindButtonText(rdram);
        if (g_vcsButtonSites.empty() && g_vcsMenuPromptSites.empty())
            return;
        const std::string set = ps2CurrentPromptSet();
        const uint64_t sig = vcsMappingSignature();
        if (set == g_vcsButtonAppliedSet && g_vcsButtonSites.size() == g_vcsButtonAppliedCount &&
            g_vcsMenuPromptSites.size() == g_vcsMenuPromptAppliedCount && sig == g_vcsMappingAppliedSig)
            return; // nothing new; sites can appear later with their menus
        for (VcsButtonTextSite &site : g_vcsButtonSites)
        {
            const std::string label = vcsButtonLabel(site.token);
            uint16_t buf[128];
            int n = 0;
            if (!label.empty())
            {
                for (char ch : label)
                    if (n < 120)
                        buf[n++] = static_cast<uint16_t>(static_cast<uint8_t>(ch));
                for (int i = site.tokenLen; i < site.originalLen && n < 120; ++i)
                    buf[n++] = site.original[i];
                if (n > site.originalLen && static_cast<int>(label.size()) <= site.originalLen)
                {
                    // A longer label ("BKSP" for "L2"): keep just the label
                    // rather than truncating the sentence.
                    n = 0;
                    for (char ch : label)
                        if (n < 120)
                            buf[n++] = static_cast<uint16_t>(static_cast<uint8_t>(ch));
                }
                if (n > site.originalLen)
                    n = -1; // does not fit: leave the game's own text
            }
            if (n < 0 || label.empty())
            {
                n = 0;
                for (int i = 0; i < site.originalLen && n < 120; ++i)
                    buf[n++] = site.original[i];
            }
            buf[n] = 0;
            for (int i = 0; i <= site.originalLen; ++i)
            {
                const uint16_t v = i <= n ? buf[i] : 0u;
                rdram[site.addr + static_cast<uint32_t>(i) * 2u] = static_cast<uint8_t>(v & 0xFFu);
                rdram[site.addr + static_cast<uint32_t>(i) * 2u + 1u] = static_cast<uint8_t>(v >> 8);
            }
        }
        // Menu strings that embed the symbol tokens: the keyboard's keycap
        // glyph stands for the gameplay meaning, so rewrite the text to the
        // key that works on that screen (ENTER on the map options, ...).
        for (VcsMenuPromptSite &site : g_vcsMenuPromptSites)
        {
            std::string text = site.original;
            if (site.kind == 1)
            {
                // The map zoom pair: one wheel prompt for the keyboard set.
                // The console sets keep the per-word labels ("LB and RB
                // buttons"), so only the keyboard set writes this string.
                if (set == "keyboard")
                    text = "Mouse Wheel";
                else if (!set.empty())
                    continue;
            }
            // In play these are help texts, whose symbols are pictures of the keys.
            else if (set == "keyboard" && ps2controls::currentContext() == ps2controls::Menus)
            {
                auto replaceAll = [](std::string &s, const std::string &from, const std::string &to)
                {
                    bool any = false;
                    for (size_t pos = s.find(from); pos != std::string::npos; pos = s.find(from, pos + to.size()))
                    {
                        s.replace(pos, from.size(), to);
                        any = true;
                    }
                    return any;
                };
                const std::string cross = vcsButtonLabel(VcsBtnCross);
                const std::string circle = vcsButtonLabel(VcsBtnCircle);
                bool changed = false;
                if (!cross.empty())
                    changed |= replaceAll(text, "~X~", cross);
                if (!circle.empty())
                    changed |= replaceAll(text, "~O~", circle);
                if (changed && text.size() > site.original.size())
                {
                    // The rewrite must fit the original allocation; try
                    // shorter phrasings ("...to display map options.").
                    std::string alt = text;
                    replaceAll(alt, " the ", " ");
                    if (alt.size() > site.original.size())
                    {
                        std::string trimmed = alt;
                        while (!trimmed.empty() && trimmed.back() == '.')
                            trimmed.pop_back();
                        alt = std::move(trimmed);
                    }
                    text = alt.size() <= site.original.size() ? alt : site.original;
                }
                else if (!changed)
                {
                    text = site.original;
                }
            }
            // A message's place may hold another one by now: leave that alone.
            const std::string &expected = site.written.empty() ? site.original : site.written;
            bool same = true;
            for (size_t i = 0; i < expected.size() && same; ++i)
            {
                const uint16_t c = vcsUtf16At(rdram, site.addr + static_cast<uint32_t>(i) * 2u);
                same = static_cast<char>(c < 256u ? c : '?') == expected[i];
            }
            if (!same)
                continue;
            site.written = text;
            for (size_t i = 0; i <= site.original.size(); ++i)
            {
                const uint16_t v = i < text.size() ? static_cast<uint16_t>(static_cast<uint8_t>(text[i])) : 0u;
                rdram[site.addr + static_cast<uint32_t>(i) * 2u] = static_cast<uint8_t>(v & 0xFFu);
                rdram[site.addr + static_cast<uint32_t>(i) * 2u + 1u] = static_cast<uint8_t>(v >> 8);
            }
        }
        g_vcsButtonAppliedSet = set;
        g_vcsButtonAppliedCount = g_vcsButtonSites.size();
        g_vcsMenuPromptAppliedCount = g_vcsMenuPromptSites.size();
        g_vcsMappingAppliedSig = sig;
        if (std::getenv("PS2X_PROMPT_TRACE") != nullptr)
            std::cerr << "[prompts] button-name text -> " << (set.empty() ? "original" : set) << " ("
                      << g_vcsButtonSites.size() << " tokens, " << g_vcsMenuPromptSites.size() << " menu strings)" << std::endl;
    }

    // Radio wheel: slow motion while it is open, as the Definitive Editions
    // do (picking a station without crashing). CTimer::ms_fTimeScale scales
    // every frame's time step (LCS 0x3D9CE4, read at 0x2B4EA0; VCS 0x4CD168,
    // at 0x2F4A60). The game's own value is kept and put back (missions use
    // it for their own slow motion).
    // Radio wheel icons (VCS): the station logos the pause menu's Audio page
    // draws (CUSTOM_ITEM_RADIO_ICONS, 0x1A9878) are textures "radio_1".."radio_9"
    // (station 0..8) in the "frontend1" dictionary, which the title menu has
    // loaded at every start. A texture record: +0 raster, +4 dictionary,
    // +0x10 name; a raster: +8 pixels, +0xC flags (log2 width bits 0-5, log2
    // height 6-11, depth from bit 12): 64x64 8-bit, the indices in rows, the
    // 256-colour palette (RGBA, alpha 0..0x80, CSM1 order) right after them.
    // Found once by their names in RAM (every 2 s until then) and handed to
    // the wheel, which keeps them in its icon cache.
    void vcsCaptureRadioIcons(const uint8_t *rdram)
    {
        static bool s_done = false;
        static int s_cooldown = 0;
        if (s_done)
            return;
        if (ps2RadioWheelIconsCached())
        {
            s_done = true;
            return;
        }
        // The frontend dictionary is in memory while the pause menu is open
        // (the title menu did not have it): look then, twice a second.
        static uint64_t s_nextFrame = 0;
        const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        // PS2X_RADIO_ICON_SCAN_ALWAYS=1 (research): look all the time, to see
        // when the dictionary arrives.
        static const bool s_always = std::getenv("PS2X_RADIO_ICON_SCAN_ALWAYS") != nullptr;
        if ((!s_always && !vcsPauseMenuOpen(rdram)) || frame < s_nextFrame)
            return;
        s_nextFrame = frame + 30u;
        (void)s_cooldown;
        auto read32 = [rdram](uint32_t a)
        {
            uint32_t v = 0;
            if (a >= 0x00100000u && a + 4u <= PS2_RAM_SIZE)
                std::memcpy(&v, rdram + a, 4);
            return v;
        };
        int found = 0;
        bool have[9] = {};
        const uint8_t *begin = rdram + 0x00100000u, *end = rdram + PS2_RAM_SIZE - 16u;
        for (const uint8_t *p = begin; found < 9 && p < end;)
        {
            p = static_cast<const uint8_t *>(std::memchr(p, 'r', static_cast<size_t>(end - p)));
            if (p == nullptr)
                break;
            const uint32_t at = static_cast<uint32_t>(p - rdram);
            ++p;
            if ((at & 3u) != 0u || std::memcmp(rdram + at, "radio_", 6) != 0 || rdram[at + 7] != 0u)
                continue;
            const int n = rdram[at + 6] - '1';
            if (n < 0 || n > 8 || have[n])
                continue;
            const uint32_t raster = read32(at - 0x10u);
            if (read32(at - 0x0Cu) == 0u || raster < 0x00100000u)
                continue;
            const uint32_t data = read32(raster + 8u), flags = read32(raster + 0xCu);
            const uint32_t w = 1u << (flags & 0x3Fu), h = 1u << ((flags >> 6) & 0x3Fu), depth = (flags >> 12) & 0xFFu;
            if (depth != 8u || w > 256u || h > 256u || data < 0x00100000u || data + w * h + 1024u > PS2_RAM_SIZE)
                continue;
            std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4u);
            const uint32_t palette = data + w * h;
            for (uint32_t k = 0; k < w * h; ++k)
            {
                const uint32_t index = rdram[data + k];
                const uint32_t csm = (index & ~0x18u) | ((index & 0x08u) << 1) | ((index & 0x10u) >> 1);
                const uint8_t *c = rdram + palette + csm * 4u;
                rgba[k * 4u + 0] = c[0];
                rgba[k * 4u + 1] = c[1];
                rgba[k * 4u + 2] = c[2];
                rgba[k * 4u + 3] = static_cast<uint8_t>(std::min(255u, c[3] * 2u));
            }
            ps2RadioWheelSetIcon(n, static_cast<int>(w), static_cast<int>(h), rgba.data());
            have[n] = true;
            ++found;
        }
        if (std::getenv("PS2X_RADIO_TRACE") != nullptr)
            std::cerr << "[radio wheel] icon scan: " << found << " of 9 (frame "
                      << g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) << ")" << std::endl;
        if (found == 9)
        {
            s_done = true;
            std::cerr << "[radio wheel] station icons taken from the game's textures" << std::endl;
        }
    }

    void radioWheelTimeScale(uint8_t *rdram, uint32_t timeScale)
    {
        static bool s_slowed = false;
        static float s_saved = 1.0f;
        // The owner's setting (default 0.02: 0.3, then 0.05, still let a fast
        // car cover too much ground while choosing).
        const float kWheelTimeScale = std::clamp(ps2WeaponWheelOpen() ? ps2HostSettings().weaponWheelSlowMo
                                                                      : ps2HostSettings().radioWheelSlowMo,
                                                 0.01f, 1.0f);
        if (ps2RadioWheelOpen() || ps2WeaponWheelOpen())
        {
            if (!s_slowed)
            {
                std::memcpy(&s_saved, rdram + timeScale, sizeof(s_saved));
                if (!std::isfinite(s_saved) || s_saved <= 0.0f || s_saved > 4.0f)
                    s_saved = 1.0f;
                s_slowed = true;
            }
            std::memcpy(rdram + timeScale, &kWheelTimeScale, sizeof(kWheelTimeScale));
        }
        else if (s_slowed)
        {
            std::memcpy(rdram + timeScale, &s_saved, sizeof(s_saved));
            s_slowed = false;
        }
    }

    uint32_t vcsRadioEntity(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_vcsFnRadioEntity)
            return 0u;
        R5900Context tmp = *ctx;
        tmp.r[4] = _mm_set_epi64x(0, 0x00514A90); // a0 = the radio/vehicle global
        g_vcsFnRadioEntity(rdram, &tmp, runtime);
        return getRegU32(&tmp, 2);
    }

    void vcsRadioUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t entity = getRegU32(ctx, 5);
        g_vcsOrigRadioUpdate(rdram, ctx, runtime);
        if (entity >= 0x00100000u && entity + 0x2BAu < PS2_RAM_SIZE)
        {
            const uint32_t station = rdram[entity + 0x2BAu];
            if (station != g_vcsRadioStation.load(std::memory_order_relaxed))
            {
                // A station change to a real slot while the runtime radio is off
                // means the player retuned (the push to the silent slot holds at
                // 9, so any departure from 9 is a real change): switch the
                // runtime radio back on.
                if (ps2MusicStationRadioOff() && station != 9u)
                {
                    ps2MusicStationSetRadioOff(false);
                    if (std::getenv("PS2X_RADIO_TRACE") != nullptr)
                        std::cerr << "[radio] station change -> radio on" << std::endl;
                }
                static const bool s_trace = std::getenv("PS2X_RADIO_TRACE") != nullptr;
                if (s_trace)
                {
                    std::ostringstream out;
                    out << "[radio] station=" << station;
                    std::cerr << out.str() << std::endl;
                }
                g_vcsRadioStation.store(station, std::memory_order_relaxed);
            }
        }
    }

    // Runs when the game applies a station change (L1 = next, R1-like = prev).
    // The custom stop is inserted after the last real station:
    //   ... 6 7 8 [Custom Soundtracks] [Radio Off] 0 ...  and the reverse.
    void vcsRadioStationGet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint32_t delta = 0u;
        std::memcpy(&delta, rdram + 0x0048613Cu, sizeof(delta));
        const uint32_t previous = g_vcsRadioStation.load(std::memory_order_relaxed);
        const bool custom = g_vcsCustomStation.load(std::memory_order_relaxed);
        bool wantCustom = false;
        bool override = false;
        if (delta == 1u) // next
        {
            if (previous == 8u && !custom)
            {
                wantCustom = true; // 8 -> Custom
                override = true;
            }
            else if (previous >= 9u && custom)
            {
                override = true; // Custom -> off (the game went 9 -> 0)
            }
        }
        else if (delta == 9u) // previous
        {
            if (previous == 0u)
                override = true; // 0 -> off
            else if (previous >= 9u && !custom)
            {
                wantCustom = true; // off -> Custom
                override = true;
            }
        }
        g_vcsOrigRadioStationGet(rdram, ctx, runtime);
        uint32_t result = getRegU32(ctx, 2) & 0xFFu;
        if (override)
        {
            result = 9u; // the shared silent slot (Radio Off / Custom)
            const uint32_t entity = vcsRadioEntity(rdram, ctx, runtime);
            if (entity >= 0x00100000u && entity + 0x2BAu < PS2_RAM_SIZE)
                rdram[entity + 0x2BAu] = 9u;
        }
        setReturnU32(ctx, result);
        g_vcsRadioStation.store(result, std::memory_order_relaxed);
        if (override)
        {
            g_vcsCustomStation.store(wantCustom, std::memory_order_relaxed);
            g_vcsOffStation.store(!wantCustom, std::memory_order_relaxed);
        }
        else
        {
            g_vcsCustomStation.store(false, std::memory_order_relaxed);
            g_vcsOffStation.store(false, std::memory_order_relaxed);
        }
        static const bool s_trace = std::getenv("PS2X_RADIO_TRACE") != nullptr;
        if (s_trace)
        {
            std::ostringstream out;
            out << "[radio] change prev=" << previous << " delta=" << delta << " -> " << result
                << (wantCustom ? " (custom)" : "") << " [575=" << static_cast<int>(rdram[0x4E4755u])
                << " 576=" << static_cast<int>(rdram[0x4E4756u]) << " 57B=" << static_cast<int>(rdram[0x4E475Bu]) << "]";
            std::cerr << out.str() << std::endl;
        }
    }

    // Radio wheel: the game's station change (0x18B8D8, run on an L1 press,
    // applies (station + step) mod 10 with the step at 0x48613C). On the
    // press the wheel plays for a choice, the step becomes "chosen - current";
    // every other press is the game's own.
    PS2Runtime::RecompiledFunction g_vcsOrigWheelStationChange = nullptr;
    void vcsWheelStationChange(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int target = g_vcsWheelTarget.exchange(-1, std::memory_order_relaxed);
        const uint32_t previous = g_vcsRadioStation.load(std::memory_order_relaxed);
        if (target < 0 || previous > 9u)
        {
            g_vcsOrigWheelStationChange(rdram, ctx, runtime);
            return;
        }
        const uint32_t step = (static_cast<uint32_t>(target) + 10u - previous) % 10u;
        std::memcpy(rdram + 0x0048613Cu, &step, sizeof(step));
        g_vcsOrigWheelStationChange(rdram, ctx, runtime);
        if (std::getenv("PS2X_RADIO_TRACE") != nullptr)
            std::cerr << "[radio] wheel: " << previous << " step " << step << " -> " << (getRegU32(ctx, 2) & 0xFFu)
                      << std::endl;
    }

    // (FUN_002a69e0 / HUD message 0xB2 was checked as the station pop-up; it is
    // not - suppressing it did not remove the logo. The pop-up is avoided by
    // keeping the station value unchanged on the custom stop instead; see
    // vcsRadioStationGet.)

    // Direct mouse look on foot (follow camera 0x29DAB0, a0 = CCam). The
    // hook converts exactly the mouse motion since the last camera update
    // into the camera's own controls (see below), so there is no stick
    // ramp-up, dead zone, lag or drift.
    PS2Runtime::RecompiledFunction g_vcsOrigFollowPedCam = nullptr;
    PS2Runtime::RecompiledFunction g_vcsOrigFollowCarCam = nullptr;

    void vcsRunCameraWithMouse(PS2Runtime::RecompiledFunction original, uint8_t *rdram, R5900Context *ctx,
                               PS2Runtime *runtime)
    {
        float yaw = 0.0f, pitch = 0.0f;
        const bool captured = runtime->padBackend().consumeMouseLook(yaw, pitch);
        const uint32_t cam = getRegU32(ctx, 4);
        const bool valid = cam >= 0x00100000u && cam + 0x240u <= PS2_RAM_SIZE;
        const bool apply = captured && (yaw != 0.0f || pitch != 0.0f) && valid;
        auto readF = [&](uint32_t off)
        {
            float v;
            std::memcpy(&v, rdram + cam + off, 4);
            return v;
        };
        auto writeF = [&](uint32_t off, float v) { std::memcpy(rdram + cam + off, &v, 4); };
        // The right stick turns the camera through the same speed: with both
        // wanted, it keeps that, and the motion is added to the result below.
        const bool together = runtime->padBackend().lookStickWithMotion();
        if (apply)
        {
            // Horizontal: one update turns by ~1.15x the speed (+0x140,
            // positive = left).
            constexpr float kAnglePerSpeed = 1.15f;
            if (!together)
                writeF(0x140u, -yaw / kAnglePerSpeed);
            // Vertical: the stick moves a target camera height (+0x228/+0x238)
            // that the camera position (+0x28, copy +0x98) eases towards,
            // which lags. Moving both by the same amount makes it immediate;
            // looking up by a small angle lowers the camera by about its
            // horizontal distance to the target times the angle.
            uint32_t target = 0;
            std::memcpy(&target, rdram + cam + 0x70u, 4);
            if (pitch != 0.0f && target >= 0x00100000u && target + 0x40u <= PS2_RAM_SIZE)
            {
                float centre[3];
                std::memcpy(centre, rdram + target + 0x30u, 12);
                const float dx = readF(0x20u) - centre[0], dy = readF(0x24u) - centre[1];
                const float distance = std::sqrt(dx * dx + dy * dy);
                const float dz = -pitch * distance;
                if (std::isfinite(dz))
                    for (uint32_t off : {0x28u, 0x98u, 0x228u, 0x238u})
                        writeF(off, readF(off) + dz);
            }
        }
        float before[2] = {}; // alpha, beta (+0x78, +0x7C)
        static const bool s_debug = std::getenv("PS2X_PAD_DEBUG") != nullptr;
        if (valid)
            std::memcpy(before, rdram + cam + 0x78u, 8);
        original(rdram, ctx, runtime);
        if (!valid)
            return;
        if (apply)
        {
            if (!together)
                writeF(0x140u, 0.0f);
            // Some updates ignore the turn speed altogether (about one in
            // 15-20, more while running); carrying the motion to the next one
            // made the view stop, then jump. Turn the result instead: the
            // camera position (+0x20, copy +0x90), its eased targets
            // (+0x220, +0x230) and direction (+0x10) about the player, and
            // the angle beta (+0x7C, increasing = counter-clockwise).
            const float want = -yaw, got = together ? 0.0f : std::remainder(readF(0x7Cu) - before[1], 6.2831853f);
            uint32_t target = 0;
            std::memcpy(&target, rdram + cam + 0x70u, 4);
            // (Slow turns came out at about 60%.)
            const bool fellShort = std::fabs(got) < 0.25f * std::fabs(want) || (got * want > 0.0f && std::fabs(got) < 0.95f * std::fabs(want));
            if (want != 0.0f && fellShort && target >= 0x00100000u &&
                target + 0x40u <= PS2_RAM_SIZE)
            {
                const float missing = want - got;
                const float c = std::cos(missing), sn = std::sin(missing);
                float centre[2];
                std::memcpy(centre, rdram + target + 0x30u, 8);
                for (uint32_t off : {0x20u, 0x90u, 0x220u, 0x230u})
                {
                    const float x = readF(off) - centre[0], y = readF(off + 4u) - centre[1];
                    writeF(off, centre[0] + x * c - y * sn);
                    writeF(off + 4u, centre[1] + x * sn + y * c);
                }
                const float fx = readF(0x10u), fy = readF(0x14u);
                writeF(0x10u, fx * c - fy * sn);
                writeF(0x14u, fx * sn + fy * c);
                writeF(0x7Cu, std::remainder(readF(0x7Cu) + missing, 6.2831853f));
            }
        }
        if (apply && ps2HostSettings().footCamera != kFootFree && runtime->padBackend().movingInput())
        {
            // Movement is camera-relative: a fast mouse turn swings the
            // wanted heading away from the player's and the game answers a
            // big difference with a skid stop. Turning the player
            // (m_fRotationCur / m_fRotationDest, ped + 0x8E0 / 0x8E4) by the
            // camera's turn keeps the difference; a "back" press still
            // flips the wanted heading and skids. Heading = beta + 90 deg.
            float after[2];
            std::memcpy(after, rdram + cam + 0x78u, 8);
            // The player turns by the mouse's turn (-yaw, what the camera was
            // asked to do), not by the camera's measured change: an update in
            // which the camera swings by itself (re-centring behind a sprinting
            // player, a wall) added that swing to the heading too, and Vic
            // turned round and ran at the camera (owner, W + Shift + mouse).
            const float measured = std::remainder(after[1] - before[1], 6.2831853f);
            const float turn = -yaw;
            if (std::fabs(measured - turn) > 0.5f)
                std::fprintf(stderr, "[mouselook] camera swung %.2f rad on its own (mouse %.2f): not applied to the player\n",
                             measured, turn);
            uint32_t ped = 0;
            std::memcpy(&ped, rdram + cam + 0x70u, 4);
            if (std::isfinite(turn) && turn != 0.0f && ped >= 0x00100000u && ped + 0x8E8u <= PS2_RAM_SIZE)
                for (uint32_t off : {0x8E0u, 0x8E4u})
                {
                    float heading;
                    std::memcpy(&heading, rdram + ped + off, 4);
                    if (std::isfinite(heading))
                    {
                        heading = std::remainder(heading + turn, 6.2831853f);
                        std::memcpy(rdram + ped + off, &heading, 4);
                    }
                }
        }
        if (s_debug)
        {
            float after[2];
            std::memcpy(after, rdram + cam + 0x78u, 8);
            uint32_t ped = 0;
            std::memcpy(&ped, rdram + cam + 0x70u, 4);
            float pos[3] = {}, heading = 0.0f, headingDest = 0.0f;
            uint32_t moveState = 0;
            if (ped >= 0x00100000u && ped + 0x8E8u <= PS2_RAM_SIZE)
            {
                std::memcpy(pos, rdram + ped + 0x30u, 12);
                std::memcpy(&heading, rdram + ped + 0x8E0u, 4);
                std::memcpy(&headingDest, rdram + ped + 0x8E4u, 4);
                std::memcpy(&moveState, rdram + ped + 0x8D4u, 4); // CPed move state: 1 still, 4 run, 5 sprint
            }
            std::fprintf(stderr, "[mouselook] f=%llu want yaw %.4f pitch %.4f got beta %.4f alpha %.4f (alpha %.4f) ped %.3f %.3f heading %.3f dest %.3f state %u moving %d\n",
                         (unsigned long long)g_ps2PresentedFrameCounter.load(), yaw, pitch, std::remainder(after[1] - before[1], 6.2831853f),
                         after[0] - before[0], after[0], pos[0], pos[1], heading, headingDest, moveState, runtime->padBackend().movingInput() ? 1 : 0);
        }
    }

    // Free aim (modern controls; the pad withholds the lock-on button while
    // the aim is held, see PSPadBackend::setFreeAimProbe). While aiming:
    //  - the player turns to face where the camera looks (vcsFreeAimPedCam);
    //  - the camera slides over the right shoulder, so the screen centre is
    //    not the player (vcsFreeAimOffsetCam, undone before the next update
    //    like the vehicle look offset);
    //  - the crosshair ray (camera through screen centre) is cast once per
    //    camera update after the game's own processing (vcsFreeAimMeasure);
    //  - the player's instant-hit shots are turned from the ped's facing to
    //    that point (vcsLineOfSightHook): spread (the shotgun's pellets) is
    //    kept, and the shot can go up or down, which the PS2 game never did
    //    without a target.
    // Where the raised gun points: the crosshair point, but at least 2 m past
    // the player. Something between the camera and the player would otherwise
    // have the arms turned backwards.
    void aimPosePoint(const uint8_t *rdram, uint32_t ped, const float *source, const float *front, float length,
                      const float *aimPoint, float *posePoint)
    {
        std::memcpy(posePoint, aimPoint, 12);
        if (ped == 0u)
            return;
        float at[3], aimed = 0.0f, player = 0.0f;
        std::memcpy(at, rdram + ped + 0x30u, 12);
        for (int i = 0; i < 3; ++i)
        {
            aimed += (aimPoint[i] - source[i]) * front[i] / length;
            player += (at[i] - source[i]) * front[i] / length;
        }
        if (!(aimed < player + 2.0f) || !std::isfinite(player))
            return;
        for (int i = 0; i < 3; ++i)
            posePoint[i] = source[i] + front[i] / length * (player + 2.0f);
    }

    // (from, to, entity to ignore, where it was blocked, people too)
    using AimRay = bool (*)(uint8_t *, R5900Context *, PS2Runtime *, const float *, const float *, uint32_t, float *, bool);

    // How much of the shoulder offset there is room for (0..1): the game has
    // already moved its camera clear of the walls, by 0.13 m, and ours goes on
    // from there. At once when a wall is near, back out slowly.
    void aimOffsetRoom(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, AimRay ray, uint32_t ped, const float *source,
                       const float *offset, float &room)
    {
        constexpr float kClear = 0.13f;
        const float length = std::sqrt(offset[0] * offset[0] + offset[1] * offset[1] + offset[2] * offset[2]);
        float free = 1.0f, to[3], hit[3];
        if (length > 0.01f && std::isfinite(length + source[0] + source[1] + source[2]))
        {
            for (int i = 0; i < 3; ++i)
                to[i] = source[i] + offset[i] * (1.0f + kClear / length);
            if (ray(rdram, ctx, runtime, source, to, ped, hit, false))
                free = std::clamp((std::hypot(hit[0] - source[0], hit[1] - source[1], hit[2] - source[2]) - kClear) / length, 0.0f, 1.0f);
        }
        room = free < room ? free : std::min(free, room + 0.05f);
    }

    // The crosshair's line starts beside the player, not at the camera: a
    // railing, a step or a post between the two is not aimed at. (Beside a wall
    // on the right that start is moved in to the player's side of it.)
    void aimRayStart(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, AimRay ray, uint32_t ped, const float *source,
                     const float *front, float length, float *start)
    {
        std::memcpy(start, source, 12);
        if (ped == 0u)
            return;
        float at[3], along = 0.0f, hit[3];
        std::memcpy(at, rdram + ped + 0x30u, 12);
        at[2] += 0.5f; // the chest
        for (int i = 0; i < 3; ++i)
            along += (at[i] - source[i]) * front[i] / length;
        if (!(along > 0.0f) || !std::isfinite(along))
            return;
        for (int i = 0; i < 3; ++i)
            start[i] = source[i] + front[i] / length * along;
        if (ray(rdram, ctx, runtime, at, start, ped, hit, false))
            for (int i = 0; i < 3; ++i)
                start[i] = at[i] + (hit[i] - at[i]) * 0.8f;
    }

    // The point a shot from the muzzle goes to: the crosshair's, or the raised
    // gun's when that one is beside or behind the muzzle.
    const float *aimShotPoint(const float *from, const float *facing, const float *aimPoint, const float *posePoint)
    {
        float ahead = 0.0f, away = 0.0f, size = 0.0f;
        for (int i = 0; i < 3; ++i)
        {
            ahead += (aimPoint[i] - from[i]) * facing[i];
            away += (aimPoint[i] - from[i]) * (aimPoint[i] - from[i]);
            size += facing[i] * facing[i];
        }
        return ahead > 0.3f * std::sqrt(away * size) ? aimPoint : posePoint;
    }

    struct VcsFreeAim
    {
        bool held = false;        // aiming this camera update
        float blend = 0.0f;       // shoulder offset, eased in and out (0..1)
        float room = 1.0f;        // the part of it that fits beside the walls (aimOffsetRoom)
        uint32_t pedCam = 0;      // the on-foot CCam of the last update
        bool pending = false; // the view of that update is still to be moved
        bool aimValid = false;
        float aimPoint[3] = {};   // where the crosshair ray meets the world (or its far end)
        float posePoint[3] = {};  // the same for the raised gun (see aimPosePoint)
        uint64_t aimFrame = 0;
        // The shoulder offset's undo: the camera position (+0x20, copy +0x50)
        // before and after the offset. The on-foot camera eases its position
        // from the last one, so an offset left in place would pile up every
        // update; each field goes back if it still holds what we wrote.
        uint32_t offsetCam = 0;
        float original[4][3] = {};
        float written[4][3] = {};
    };
    VcsFreeAim g_vcsFreeAim;

    void vcsFreeAimUndoOffset(uint8_t *rdram)
    {
        VcsFreeAim &aim = g_vcsFreeAim;
        if (aim.offsetCam == 0u)
            return;
        const uint32_t fields[4] = {0x10u, 0x20u, 0x50u, 0x60u}; // Front, Source, its copy, Up
        for (int f = 0; f < 4; ++f)
            if (std::memcmp(rdram + aim.offsetCam + fields[f], aim.written[f], 12) == 0)
                std::memcpy(rdram + aim.offsetCam + fields[f], aim.original[f], 12);
        aim.offsetCam = 0u;
    }

    // Walking while aiming: the player goes where the stick points, the gun to
    // the crosshair. Both games turn the thighs up to 50 degrees towards the way
    // walked, with the forward or the back walk; the body takes the rest here.
    // (Their side steps, playerleft / playerright, kick the legs sideways.)
    struct AimWalk
    {
        float turn = 0.0f; // of the body, from the camera's heading
        float legs = 0.0f; // of the thighs, from the body
        bool back = false;
        float way = 0.0f;  // walked this update (the world's), see walkedWay
        bool walked = false;
        void stand()
        {
            turn *= 0.7f;
            legs *= 0.7f;
        }
        // angle: of the stick, 0 forward, left positive. A long gun is held with
        // the chest some 60 degrees to the right: legs turned left wind the
        // waist up, and so do legs turned far right. So to the left they walk
        // backwards, to the back right forwards, and on those diagonals they
        // stay turned right and step a little sideways.
        void step(float angle, bool longGun)
        {
            constexpr float kDegree = 0.017453293f;
            const float slack = (back ? -8.0f : 8.0f) * kDegree;
            back = longGun ? angle > 30.0f * kDegree + slack || angle < -155.0f * kDegree - slack
                           : std::abs(angle) > 107.0f * kDegree + slack;
            float steps = !back ? angle : angle > 0.0f ? angle - 180.0f * kDegree : angle + 180.0f * kDegree;
            if (longGun)
                steps = std::max(steps, -105.0f * kDegree);
            // The back walk crosses the legs when the thighs are turned: all of it is the body's.
            const float thighs = !back ? std::clamp(steps * 0.45f, -40.0f * kDegree, 40.0f * kDegree)
                                       : longGun ? std::min(steps + 90.0f * kDegree, 0.0f) : 0.0f;
            turn += (steps - thighs - turn) * 0.25f;
            legs += (thighs - legs) * 0.25f;
        }
        // The game turns the thighs (50 degrees at most) and the walk together,
        // by the way walked: it gets the thighs' way, and moved() sets the walk.
        float walkedWay(float stickWay, float heading)
        {
            way = stickWay;
            walked = true;
            return std::remainder(heading + legs + (back ? 3.1415927f : 0.0f), 6.2831853f);
        }
        void moved(uint8_t *rdram, uint32_t speed)
        {
            float v[2];
            std::memcpy(v, rdram + speed, 8);
            const float length = std::sqrt(v[0] * v[0] + v[1] * v[1]);
            if (walked && std::isfinite(length + way))
            {
                v[0] = -std::sin(way) * length;
                v[1] = std::cos(way) * length;
                std::memcpy(rdram + speed, v, 8);
            }
            walked = false;
        }
    };
    AimWalk g_aimWalk; // one game per program

    bool vcsAimPose(const uint8_t *rdram, PS2Runtime *runtime);
    uint32_t vcsAimEntity(const uint8_t *rdram, uint32_t ped);
    float vcsReadF(const uint8_t *rdram, uint32_t address);

    void vcsFreeAimPedCam(uint8_t *rdram, PS2Runtime *runtime, uint32_t cam)
    {
        VcsFreeAim &aim = g_vcsFreeAim;
        aim.held = ps2HostSettings().freeAim && runtime->padBackend().freeAimHeld() && vcsFreeAimWeapon(rdram);
        if (aim.blend == 0.0f)
            aim.room = 1.0f; // not the last aim's
        aim.blend = std::clamp(aim.blend + (aim.held ? 0.25f : -0.25f), 0.0f, 1.0f);
        aim.pedCam = cam;
        aim.pending = true;
        g_ps2Crosshair.store(aim.held, std::memory_order_relaxed);
        static const bool s_log = std::getenv("PS2X_FREE_AIM_LOG") != nullptr;
        if (s_log)
        {
            static bool s_lastHeld = false;
            if (aim.held != s_lastHeld)
                std::fprintf(stderr, "[freeaim] f=%llu held=%d (pad %d, weapon %d)\n",
                             (unsigned long long)g_ps2PresentedFrameCounter.load(std::memory_order_relaxed), aim.held ? 1 : 0,
                             runtime->padBackend().freeAimHeld() ? 1 : 0, vcsFreeAimWeapon(rdram) ? 1 : 0);
            s_lastHeld = aim.held;
        }
        if (!aim.held)
            g_aimWalk = {};
        if (!aim.held || cam < 0x00100000u || cam + 0x80u > PS2_RAM_SIZE)
            return;
        if (static uint64_t s_next = 0; s_log && g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) >= s_next)
        {
            s_next = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) + 10u;
            const uint32_t p = vcsPlayerPed(rdram);
            std::fprintf(stderr, "[freeaim] v=%llu pose %d moving %d state %u move %u target 0x%x slot %d group 0x%x heading %.2f -> %.2f camera %.2f at %.2f %.2f\n",
                         (unsigned long long)runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed),
                         vcsAimPose(rdram, runtime) ? 1 : 0, runtime->padBackend().movingInput() ? 1 : 0,
                         vcsRead32(rdram, p + 0x8C4u), vcsRead32(rdram, p + 0x8D4u), vcsAimEntity(rdram, p),
                         static_cast<int8_t>(rdram[p + 0x789u]), vcsRead32(rdram, p + 0x308u),
                         vcsReadF(rdram, p + 0x8E0u), vcsReadF(rdram, p + 0x8E4u),
                         std::atan2(-vcsReadF(rdram, cam + 0x10u), vcsReadF(rdram, cam + 0x14u)),
                         vcsReadF(rdram, p + 0x30u), vcsReadF(rdram, p + 0x34u));
        }
        // Face the camera (walking: see vcsMouseCamera).
        if (runtime->padBackend().movingInput())
            return;
        uint32_t ped = 0;
        std::memcpy(&ped, rdram + cam + 0x70u, 4);
        if (ped == 0u || ped != vcsPlayerPed(rdram))
            return;
        // Face the camera's direction: GTA headings point along
        // (-sin h, cos h), current and wanted (+0x8E0, +0x8E4).
        float front[3];
        std::memcpy(front, rdram + cam + 0x10u, 12);
        if (!(std::fabs(front[0]) + std::fabs(front[1]) > 1e-4f))
            return;
        g_aimWalk.stand();
        const float heading = std::remainder(std::atan2(-front[0], front[1]) + g_aimWalk.turn, 6.2831853f);
        if (std::isfinite(heading))
            for (uint32_t off : {0x8E0u, 0x8E4u})
                std::memcpy(rdram + ped + off, &heading, 4);
    }

    // PS2X_VCS_PED_DUMP=<every>: dump the player ped (0x1000 bytes) to
    // ped_<frame>_m<camera mode>.bin every that many frames (reverse
    // engineering aid; runs from the per-frame hook, any camera mode).
    void vcsPedDump(uint8_t *rdram)
    {
        {
            static const uint64_t s_every = []()
            {
                const char *env = std::getenv("PS2X_VCS_PED_DUMP");
                return env ? std::strtoull(env, nullptr, 10) : 0ull;
            }();
            static uint64_t s_next = 0;
            const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
            if (s_every != 0u && frame >= s_next)
            {
                s_next = frame + s_every;
                if (const uint32_t ped = vcsPlayerPed(rdram); ped != 0u && ped + 0x1000u <= PS2_RAM_SIZE)
                {
                    uint16_t mode = 0;
                    std::memcpy(&mode, rdram + 0x006F4540u, 2);
                    char path[64];
                    std::snprintf(path, sizeof(path), "ped_%llu_m%u.bin", (unsigned long long)frame, mode);
                    if (FILE *f = std::fopen(path, "wb"))
                    {
                        std::fwrite(rdram + ped, 1, 0x1000, f);
                        std::fclose(f);
                    }
                }
            }
        }
    }

    // The aiming pose, as in LCS (see lcsAiming): the game's own free aim, with
    // its invisible target (ped +0xCF8, "point gun at" +0x820, on: bit 51 of
    // +0xCC8) kept on our crosshair, and our camera.
    float vcsReadF(const uint8_t *rdram, uint32_t address)
    {
        float v;
        std::memcpy(&v, rdram + address, 4);
        return v;
    }

    bool vcsAiming(const uint8_t *rdram, PS2Runtime *runtime)
    {
        static const bool s_off = std::getenv("PS2X_NO_AIM_POSE") != nullptr;
        const VcsFreeAim &aim = g_vcsFreeAim;
        if (s_off || !aim.held || !aim.aimValid || !runtime->padBackend().freeAimHeld() || !vcsFreeAimWeapon(rdram))
            return false;
        return g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) <= aim.aimFrame + 8u; // else another camera took over
    }

    void retryWatchTexts(PS2Runtime &runtime, uint32_t textGet); // below (mission retry)

    // The scope (camera modes sniper, camera, binoculars) turns with the left
    // stick, so also with the walking keys. Here the mouse (and motion) turn it
    // like the other views, and outside the Classic layout the right stick does.
    struct ScopeView
    {
        uint32_t camera, stickX, stickY, returnX, returnY; // the view, its two stick readers and their calls
        uint32_t rightX, rightY;                           // readers of the right stick
        uint32_t zoomIn, zoomOut, returnIn, returnOut;     // the zoom buttons' readers and their calls
        uint32_t pitch, yaw, fov;                          // in the camera
        uint32_t rangeX, rangeY;                           // the stick readers' calls at the shooting range (0: none)
    };
    constexpr ScopeView kVcsScope{0x00297CB8u, 0x00286928u, 0x00286A20u, 0x00298054u, 0x00298074u,
                                  0x00286AF0u, 0x00286B20u, 0x00286768u, 0x002867A8u, 0x00297F00u, 0x00297E98u, 0x78u, 0x7Cu, 0x134u,
                                  0x00234434u, 0x00234450u};
    constexpr ScopeView kLcsScope{0x0027D440u, 0x00172408u, 0x00172498u, 0x0027D7B0u, 0x0027D7D0u,
                                  0x00172568u, 0x00172588u, 0x00172228u, 0x00172298u, 0x0027D68Cu, 0x0027D630u, 0xE0u, 0xF0u, 0xE8u, 0u, 0u};
    PS2Runtime::RecompiledFunction g_scopeCamera = nullptr, g_scopeStick[2] = {}, g_scopeRight[2] = {}, g_scopeZoom[2] = {};

    // VCS, Phil's shooting range: the script (command 0x4D6) ties the player to
    // the spot, always aiming (bit 53 of ped +0xCC8). The left stick moves the
    // free aim's target; so do the mouse and the right stick (vcsRangeAim).
    bool vcsAtShootingRange(const uint8_t *rdram)
    {
        const uint32_t ped = vcsPlayerPed(rdram);
        return ped != 0u && (rdram[ped + 0xCC8u + 6u] & 0x20u) != 0u;
    }

    template <const ScopeView &kView, int kAxis>
    void scopeStick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t caller = getRegU32(ctx, 31);
        const bool range = kView.rangeX != 0u && caller == (kAxis == 0 ? kView.rangeX : kView.rangeY) && vcsAtShootingRange(rdram);
        if (!range && caller != (kAxis == 0 ? kView.returnX : kView.returnY))
            return g_scopeStick[kAxis](rdram, ctx, runtime);
        if (ps2HostSettings().gamepadLayout != ps2controls::GamepadLayout::Classic)
            return g_scopeRight[kAxis](rdram, ctx, runtime); // (pad), returns to our caller
        if (runtime->padBackend().movingKeys())
        {
            setReturnU32(ctx, 0u);
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        g_scopeStick[kAxis](rdram, ctx, runtime);
    }

    // The keys to walk forward and back also zoom in and out, as does the mouse
    // wheel (g_scopeWheel: + in, - out, this frame).
    int g_scopeWheel = 0;
    template <const ScopeView &kView, bool kIn>
    void scopeZoom(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int keys = g_scopeWheel != 0 ? g_scopeWheel : runtime->padBackend().forwardKeys();
        if (getRegU32(ctx, 31) == (kIn ? kView.returnIn : kView.returnOut) && keys != 0)
        {
            setReturnU32(ctx, (keys > 0) == kIn ? 1u : 0u);
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        g_scopeZoom[kIn ? 0 : 1](rdram, ctx, runtime);
    }

    template <const ScopeView &kView>
    void scopeCamera(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_scopeWheel = ps2PadScopeFrame();
        float yaw = 0.0f, pitch = 0.0f;
        const uint32_t cam = getRegU32(ctx, 4);
        if (runtime->padBackend().consumeMouseLook(yaw, pitch) && cam >= 0x00100000u && cam + 0x240u <= PS2_RAM_SIZE)
        {
            const float zoom = std::clamp(vcsReadF(rdram, cam + kView.fov) / 70.0f, 0.05f, 1.0f); // slower when zoomed in
            const float turned = vcsReadF(rdram, cam + kView.yaw) - yaw * zoom, raised = vcsReadF(rdram, cam + kView.pitch) + pitch * zoom;
            if (std::isfinite(turned) && std::isfinite(raised)) // the game keeps both in range
            {
                std::memcpy(rdram + cam + kView.yaw, &turned, 4);
                std::memcpy(rdram + cam + kView.pitch, &raised, 4);
            }
        }
        g_scopeCamera(rdram, ctx, runtime);
    }

    template <const ScopeView &kView>
    void storiesInstallScope(PS2Runtime &runtime)
    {
        if ((g_scopeCamera = runtime.lookupFunction(kView.camera)))
            runtime.replaceFunction(kView.camera, &scopeCamera<kView>);
        if ((g_scopeZoom[0] = runtime.lookupFunction(kView.zoomIn)))
            runtime.replaceFunction(kView.zoomIn, &scopeZoom<kView, true>);
        if ((g_scopeZoom[1] = runtime.lookupFunction(kView.zoomOut)))
            runtime.replaceFunction(kView.zoomOut, &scopeZoom<kView, false>);
        g_scopeRight[0] = runtime.lookupFunction(kView.rightX);
        g_scopeRight[1] = runtime.lookupFunction(kView.rightY);
        g_scopeStick[0] = runtime.lookupFunction(kView.stickX);
        g_scopeStick[1] = runtime.lookupFunction(kView.stickY);
        if (!g_scopeRight[0] || !g_scopeRight[1] || !g_scopeStick[0] || !g_scopeStick[1])
            return;
        runtime.replaceFunction(kView.stickX, &scopeStick<kView, 0>);
        runtime.replaceFunction(kView.stickY, &scopeStick<kView, 1>);
    }

    // CPad's step that turns this frame's button presses into letters for the
    // cheat check (VCS 0x2850D8, LCS 0x170A10; not called while the game is
    // paused). A waiting cheat goes in whole: its letters into the pad's
    // history (newest first), the last one through the game's own check.
    PS2Runtime::RecompiledFunction g_storiesOrigCheatKeys = nullptr, g_storiesCheatCheck = nullptr;
    template <uint32_t kHistory>
    void storiesCheatKeys(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t history = getRegU32(ctx, 4) + kHistory;
        const std::string letters = history + 16u <= PS2_RAM_SIZE ? ps2CheatsTake() : std::string();
        if (letters.size() < 2u || letters.size() > 10u)
            return g_storiesOrigCheatKeys(rdram, ctx, runtime);
        for (size_t i = 0; i + 1u < letters.size(); ++i)
            rdram[history + i] = static_cast<uint8_t>(letters[letters.size() - 2u - i]);
        SET_GPR_U32(ctx, 5, static_cast<uint8_t>(letters.back()));
        g_storiesCheatCheck(rdram, ctx, runtime); // (pad, letter), returns to our caller
    }

    template <uint32_t kKeys, uint32_t kCheck, uint32_t kHistory>
    void storiesInstallCheats(PS2Runtime &runtime)
    {
        g_storiesCheatCheck = runtime.lookupFunction(kCheck);
        if (g_storiesCheatCheck != nullptr && (g_storiesOrigCheatKeys = runtime.lookupFunction(kKeys)))
            runtime.replaceFunction(kKeys, &storiesCheatKeys<kHistory>);
    }

    // Something else can end the pose while the button is held (a bump, a
    // landing): the player then stands idle (state 1) with the game's own free
    // aim still on, and would not raise the gun again. True after a moment of
    // that, until the game has switched its aim off: the button counts as
    // released, and the next frame starts over.
    bool aimPoseDropped(PS2Runtime *runtime, uint32_t state, bool ownAim)
    {
        static uint64_t s_idleSince = 0; // one game per program
        const uint64_t now = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
        if (!ownAim || state != 1u || runtime->padBackend().movingInput())
        {
            s_idleSince = 0;
            return false;
        }
        if (s_idleSince == 0u)
            s_idleSince = now;
        return now > s_idleSince + 15u;
    }

    // The one-armed guns' aiming animation only moves the arm, so the player can
    // walk with it. The two-handed one moves the whole body. For walking, its
    // tracks for the root, the hips, the spine and the legs are taken out and it is marked
    // as partial (0x10, like the one-armed ones): the walk keeps those bones.
    // Both games: animations are a list at (model +0x18), each with flags (+8),
    // a record per bone (+0x1C) naming its track (+0x14; VCS also +0x1C for
    // packed ones) and its number (+0x30).
    bool g_aimTwoHanded = false;
    struct AimAnim
    {
        uint32_t number, bones, legs, recordSize; // the legs are the last bones, from `legs`
        bool secondTrack;
    };
    constexpr AimAnim kVcsAimAnim{0xD6u, 25u, 17u, 0x20u, true};
    constexpr AimAnim kLcsAimAnim{0xC9u, 24u, 16u, 0x1Cu, false};
    struct
    {
        uint32_t anim = 0u, clip = 0u, root = 0u, hips = 0u, spine = 0u; // the animation changed last, and the tracks taken out
    } g_aimFreed;
    void storiesAimFreeLegs(uint8_t *rdram, uint32_t model, const AimAnim &kind)
    {
        const auto valid = [](uint32_t p) { return p >= 0x00100000u && p + 0x400u <= PS2_RAM_SIZE; };
        uint32_t list = valid(model) ? vcsRead32(rdram, model + 0x18u) : 0u;
        uint32_t anim = valid(list) ? vcsRead32(rdram, list) : 0u;
        for (int i = 0; i < 32 && valid(anim); ++i, anim = vcsRead32(rdram, anim))
        {
            if ((vcsRead32(rdram, anim + 0x30u) & 0xFFFFu) != kind.number)
                continue;
            const uint32_t bones = vcsRead32(rdram, anim + 0x18u) & 0xFFFFu, tracks = vcsRead32(rdram, anim + 0x1Cu);
            if (bones != kind.bones || !valid(tracks))
                continue; // not a person
            if (const uint32_t root = vcsRead32(rdram, tracks + 0x14u), hips = vcsRead32(rdram, tracks + kind.recordSize + 0x14u),
                               spine = vcsRead32(rdram, tracks + 2u * kind.recordSize + 0x14u);
                valid(root) && valid(hips) && valid(spine))
                g_aimFreed = {anim, vcsRead32(rdram, anim + 0x20u), root, hips, spine};
            vcsWrite32(rdram, anim + 8u, vcsRead32(rdram, anim + 8u) | 0x10u);
            for (uint32_t bone = 0u; bone < kind.bones; bone = bone == 2u ? kind.legs : bone + 1u)
            {
                vcsWrite32(rdram, tracks + bone * kind.recordSize + 0x14u, 0u);
                if (kind.secondTrack)
                    vcsWrite32(rdram, tracks + bone * kind.recordSize + 0x1Cu, 0u);
            }
        }
    }

    // The body's own turn (carrying a rifle it stands side-on) is in the root,
    // which now is the walk's: the bone above the spine takes the difference,
    // so that the upper body faces as in the aiming animation. Not the spine
    // itself: the thighs hang from it.
    struct Turn4
    {
        float x = 0.0f, y = 0.0f, z = 0.0f, w = 1.0f;
        Turn4 operator*(const Turn4 &b) const
        {
            return {w * b.x + x * b.w + y * b.z - z * b.y, w * b.y - x * b.z + y * b.w + z * b.x,
                    w * b.z + x * b.y - y * b.x + z * b.w, w * b.w - x * b.x - y * b.y - z * b.z};
        }
        Turn4 back() const { return {-x, -y, -z, w}; }
        static Turn4 mix(const Turn4 &a, Turn4 b, float t)
        {
            const float side = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0.0f ? -1.0f : 1.0f;
            Turn4 q{a.x + (side * b.x - a.x) * t, a.y + (side * b.y - a.y) * t, a.z + (side * b.z - a.z) * t, a.w + (side * b.w - a.w) * t};
            const float length = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            if (!(length > 1e-4f))
                return a;
            return {q.x / length, q.y / length, q.z / length, q.w / length};
        }
    };

    float halfFloat(const uint8_t *p)
    {
        uint16_t h = 0;
        std::memcpy(&h, p, 2);
        const int exponent = (h >> 10) & 31, fraction = h & 1023;
        const float v = exponent == 0 ? std::ldexp(static_cast<float>(fraction), -24)
                                      : std::ldexp(static_cast<float>(1024 + fraction), exponent - 25);
        return (h & 0x8000u) != 0u ? -v : v;
    }

    // A packed track at a time: {flags (1 turn, 2 place, VCS 8 / LCS 0x10 packed), count},
    // keys; each key is a turn and the time since the last, as half floats.
    bool animTurnAt(const uint8_t *rdram, uint32_t track, float time, Turn4 &out)
    {
        const uint32_t head = vcsRead32(rdram, track), keys = vcsRead32(rdram, track + 4u);
        const uint32_t count = head >> 16, size = (head & 2u) != 0u ? 16u : 10u;
        if ((head & 1u) == 0u || (head & 0x18u) == 0u || count == 0u || count > 512u || keys < 0x00100000u || keys + count * size > PS2_RAM_SIZE)
            return false;
        const auto key = [&](uint32_t i)
        {
            const uint8_t *k = rdram + keys + i * size;
            return Turn4{halfFloat(k), halfFloat(k + 2), halfFloat(k + 4), halfFloat(k + 6)};
        };
        out = key(0);
        for (uint32_t i = 1; i < count; ++i)
        {
            const float step = halfFloat(rdram + keys + i * size + 8u);
            if (time <= step)
            {
                out = Turn4::mix(key(i - 1u), key(i), step > 0.0f ? std::clamp(time / step, 0.0f, 1.0f) : 1.0f);
                return true;
            }
            time -= step;
            out = key(i);
        }
        return true;
    }

    // The aiming animation, if it runs: the bones up to the upper spine and, for
    // one storiesAimFreeLegs changed, how it would turn the lower three.
    struct AimSpine
    {
        uint32_t bone[4] = {}; // root, hips, spine, upper spine
        Turn4 now[4];
        Turn4 posed; // root * hips * spine
        float amount = 0.0f;
        bool freed = false; // else a one-armed one: the arm only, the body walks
        Turn4 walked() const { return now[0] * now[1] * now[2]; }
        void setUpper(uint8_t *rdram, const Turn4 &upper) const
        {
            if (std::isfinite(upper.x + upper.y + upper.z + upper.w))
                std::memcpy(rdram + bone[3] + 8u, &upper, 16);
        }
    };
    bool storiesAimSpine(const uint8_t *rdram, uint32_t model, const AimAnim &kind, AimSpine &out)
    {
        const auto valid = [](uint32_t p) { return p >= 0x00100000u && p + 0x400u <= PS2_RAM_SIZE; };
        const uint32_t list = valid(model) ? vcsRead32(rdram, model + 0x18u) : 0u;
        uint32_t anim = valid(list) ? vcsRead32(rdram, list) : 0u;
        for (int i = 0; i < 32 && valid(anim); ++i, anim = vcsRead32(rdram, anim))
        {
            const uint32_t tracks = vcsRead32(rdram, anim + 0x1Cu);
            if ((vcsRead32(rdram, anim + 0x30u) & 0xFFFFu) != kind.number || !valid(tracks) || vcsRead32(rdram, tracks + 0x14u) != 0u)
                continue; // neither storiesAimFreeLegs' nor one-armed: those have no root track
            out.freed = anim == g_aimFreed.anim && vcsRead32(rdram, anim + 0x20u) == g_aimFreed.clip;
            if (!out.freed && g_aimTwoHanded)
                continue;
            const uint32_t bones = vcsRead32(rdram, list + 0x10u);
            if (!valid(bones))
                return false;
            for (uint32_t b = 0; b < 4u; ++b)
            {
                if (!valid(out.bone[b] = vcsRead32(rdram, bones + b * 0x18u + 0x10u)))
                    return false;
                std::memcpy(&out.now[b], rdram + out.bone[b] + 8u, 16);
            }
            const float time = vcsReadF(rdram, anim + 0x28u);
            out.amount = std::clamp(vcsReadF(rdram, anim + 0x10u), 0.0f, 1.0f);
            if (!out.freed)
                return true;
            Turn4 root, hips, spine;
            if (!animTurnAt(rdram, g_aimFreed.root, time, root) || !animTurnAt(rdram, g_aimFreed.hips, time, hips) ||
                !animTurnAt(rdram, g_aimFreed.spine, time, spine))
                return false;
            out.posed = root * hips * spine;
            return true;
        }
        return false;
    }

    // After the model's animations were blended into its bones.
    void storiesAimTurnSpine(uint8_t *rdram, uint32_t model, const AimAnim &kind)
    {
        AimSpine spine;
        if (storiesAimSpine(rdram, model, kind, spine) && spine.freed)
            spine.setUpper(rdram, Turn4::mix(spine.now[3], spine.walked().back() * spine.posed * spine.now[3], spine.amount));
    }

    // Walking diagonally while facing the camera's way (kFootFaces). The games
    // turn each thigh about its own length there, so a bent knee throws the
    // shin out sideways. Here the hips turn part of the way and the whole legs
    // the rest, both about the upright axis, and the chest stays in front.
    struct FootTurn
    {
        float way = 0.0f; // of the legs, left positive, eased
        uint64_t last = 0;
        float amount = 0.0f; // less while the standing animation comes in
        // quaternion: the thigh's the game is about to turn by `angle`.
        // idle: the numbers of the standing animations.
        bool thigh(uint8_t *rdram, uint32_t model, uint32_t quaternion, float angle, bool first, uint32_t idle, uint32_t idle2)
        {
            const auto valid = [](uint32_t p) { return p >= 0x00100000u && p + 0x400u <= PS2_RAM_SIZE; };
            const uint32_t list = valid(model) ? vcsRead32(rdram, model + 0x18u) : 0u;
            const uint32_t bones = valid(list) ? vcsRead32(rdram, list + 0x10u) : 0u;
            uint32_t bone[4]; // root, hips, spine (the thighs hang from it), upper spine
            Turn4 now[4], leg;
            if (!valid(bones) || !valid(quaternion) || !std::isfinite(angle))
                return false;
            for (uint32_t b = 0; b < 4u; ++b)
            {
                if (!valid(bone[b] = vcsRead32(rdram, bones + b * 0x18u + 0x10u)))
                    return false;
                std::memcpy(&now[b], rdram + bone[b] + 8u, 16);
            }
            std::memcpy(&leg, rdram + quaternion, 16);
            const auto upright = [](float a) { return Turn4{0.0f, 0.0f, std::sin(a * 0.5f), std::cos(a * 0.5f)}; };
            const auto set = [&](uint32_t at, const Turn4 &q)
            {
                if (std::isfinite(q.x + q.y + q.z + q.w))
                    std::memcpy(rdram + at, &q, 16);
            };
            if (first)
            {
                const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
                if (frame > last + 6u)
                    way = 0.0f;
                last = frame;
                way += (angle - way) * 0.25f;
                float standing = 0.0f;
                uint32_t anim = vcsRead32(rdram, list);
                for (int i = 0; i < 32 && valid(anim); ++i, anim = vcsRead32(rdram, anim))
                    if (const uint32_t number = vcsRead32(rdram, anim + 0x30u) & 0xFFFFu; number == idle || number == idle2)
                        standing = std::max(standing, vcsReadF(rdram, anim + 0x10u));
                amount = way * std::clamp(1.0f - 2.0f * standing, 0.0f, 1.0f); // the game stops turning them at 0.5
                const Turn4 above = now[0] * now[1], body = above * now[2];
                set(bone[3] + 8u, body.back() * upright(-amount * (kHips - kChest)) * body * now[3]);
                now[2] = above.back() * upright(amount * kHips) * body;
                set(bone[2] + 8u, now[2]);
            }
            const Turn4 body = now[0] * now[1] * now[2];
            set(quaternion, body.back() * upright(amount * (1.0f - kHips)) * body * leg);
            return true;
        }
        static constexpr float kHips = 0.7f, kChest = 0.2f; // shares of the way
    };
    FootTurn g_footTurn;

    // The side steps stay while the player comes to a halt.
    bool footStopping(uint32_t group, uint32_t back, bool moving)
    {
        static uint64_t s_moved = 0;
        const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        if (moving)
            s_moved = frame;
        return !moving && group >= back && group < back + 6u && frame <= s_moved + 20u;
    }

    // CPedIK::PointGunInDirection (ik, yaw, pitch): turns the upper spine from
    // where the aiming animation leaves it to the target, by 50 degrees at
    // most, counted from the body's heading. Made for a player who stands
    // facing it. So with the walk's legs it is asked as for that stance, and the
    // upper body then gets the direction it found, whatever is below it.
    // One-armed guns point with the arm, which reaches 5 degrees outwards only:
    // there the walking upper body is turned to face the camera's way first.
    struct AimIk
    {
        uint32_t ik, heading, hierarchy; // in the ped, in the ped, function (model)
    };
    constexpr AimIk kVcsAimIk{0x330u, 0x8E0u, 0x0019B478u};
    constexpr AimIk kLcsAimIk{0x310u, 0x4E0u, 0x0017C760u};
    void storiesPointGun(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t ped, const AimAnim &kind,
                         const AimIk &at, float camera, PS2Runtime::RecompiledFunction original)
    {
        AimSpine spine;
        static const PS2Runtime::RecompiledFunction s_hierarchyOf = runtime->lookupFunction(at.hierarchy);
        if (s_hierarchyOf == nullptr || !storiesAimSpine(rdram, vcsRead32(rdram, ped + 0x50u), kind, spine))
            return original(rdram, ctx, runtime);
        runtime->eeScheduler().beginHostCall(); // whole: the bones are borrowed until it returns
        const R5900Context saved = *ctx;
        SET_GPR_U32(ctx, 4, vcsRead32(rdram, ped + 0x50u));
        s_hierarchyOf(rdram, ctx, runtime);
        const uint32_t hierarchy = getRegU32(ctx, 2);
        *ctx = saved;
        const uint32_t matrices = hierarchy >= 0x00100000u && hierarchy + 0x40u <= PS2_RAM_SIZE ? vcsRead32(rdram, hierarchy + 0x28u) : 0u;
        const bool known = matrices >= 0x00100000u && matrices + 0x100u <= PS2_RAM_SIZE;

        float front[2], heading, row[2] = {};
        std::memcpy(front, rdram + ped + 0x10u, 8);
        std::memcpy(&heading, rdram + ped + at.heading, 4);
        // The body as it is drawn, not g_aimWalk.turn: that is a frame ahead of it.
        const float turn = std::remainder(std::atan2(-front[0], front[1]) - camera, 6.2831853f);
        if (!std::isfinite(turn))
        {
            runtime->eeScheduler().endHostCall();
            return original(rdram, ctx, runtime);
        }
        const float facing[2] = {-std::sin(camera), std::cos(camera)};
        const Turn4 walked = spine.walked();
        // One-armed: the walk's own swing goes too (its third axis points sideways);
        // it jumps where the forward walk changes to the back walk.
        const Turn4 chest = walked * spine.now[3];
        const float swing = std::atan2(2.0f * (chest.x * chest.z + chest.w * chest.y),
                                       2.0f * (chest.w * chest.x - chest.y * chest.z)) + 1.5707963f; // 0 as when standing
        const float undo = spine.freed ? turn : std::remainder(turn + swing, 6.2831853f) * spine.amount;
        const Turn4 undoTurn{0.0f, 0.0f, std::sin(-0.5f * undo), std::cos(0.5f * undo)}; // about the body's upright axis
        // The spine's third axis, which the step takes from the last frame's matrices.
        float axisWorld[2] = {};
        if (known)
            std::memcpy(row, rdram + matrices + 0xA0u, 8);
        if (spine.freed)
        {
            const Turn4 &p = spine.posed;
            const float axis[2] = {2.0f * (p.x * p.z + p.w * p.y), 2.0f * (p.y * p.z - p.w * p.x)};
            axisWorld[0] = facing[1] * axis[0] + facing[0] * axis[1];
            axisWorld[1] = facing[1] * axis[1] - facing[0] * axis[0];
            spine.setUpper(rdram, spine.posed.back() * walked * spine.now[3]);
        }
        else
        {
            const float c = std::cos(turn), s = std::sin(turn); // as seen from the camera's direction
            axisWorld[0] = c * row[0] + s * row[1];
            axisWorld[1] = c * row[1] - s * row[0];
            spine.setUpper(rdram, walked.back() * undoTurn * walked * spine.now[3]);
        }
        if (known)
            std::memcpy(rdram + matrices + 0xA0u, axisWorld, 8);
        std::memcpy(rdram + ped + 0x10u, facing, 8);
        std::memcpy(rdram + ped + at.heading, &camera, 4);

        original(rdram, ctx, runtime);

        if (spine.freed)
        {
            Turn4 upper;
            std::memcpy(&upper, rdram + spine.bone[3] + 8u, 16);
            spine.setUpper(rdram, walked.back() * undoTurn * spine.posed * upper);
        }
        std::memcpy(rdram + ped + 0x10u, front, 8);
        std::memcpy(rdram + ped + at.heading, &heading, 4);
        if (known)
            std::memcpy(rdram + matrices + 0xA0u, row, 8);
        runtime->eeScheduler().endHostCall();
        static const bool s_trace = std::getenv("PS2X_AIM_TRACE") != nullptr;
        if (s_trace)
        {
            float last[2] = {}; // the chest's third axis in the last frame drawn
            if (known)
            {
                std::memcpy(last, rdram + matrices + 0xE0u, 8);
                const float *m = reinterpret_cast<const float *>(rdram + matrices + 0x40u), *at = reinterpret_cast<const float *>(rdram + ped + 0x30u);
                std::fprintf(stderr, "[aimhips] axes %.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f camera %.3f at %.3f %.3f\n", m[0], m[1], m[2], m[4], m[5],
                             m[6], m[8], m[9], m[10], camera, at[0], at[1]);
            }
            std::fprintf(stderr, "[aimlast] %.1f walk %.1f swing %.1f ", 57.29578f * std::remainder(std::atan2(last[0], -last[1]) - camera, 6.2831853f), 57.29578f * g_aimWalk.turn,
                         57.29578f * swing);
            std::fprintf(stderr, "[aimik] from %x ask %.1f %.1f body %.1f | turn %.0f yaw %.0f pitch %.0f axis %.2f %.2f was %.2f %.2f\n",
                         getRegU32(&saved, 31), 57.29578f * saved.f[12], 57.29578f * saved.f[13], 57.29578f * heading, 57.29578f * turn,
                         57.29578f * vcsReadF(rdram, ped + at.ik + 0xCu), 57.29578f * vcsReadF(rdram, ped + at.ik + 0x10u),
                         axisWorld[0], axisWorld[1], row[0], row[1]);
        }
    }

    // PS2X_AIM_TRACE=1: the player's animations and the upper body's turn at every step.
    void storiesAimTrace(const uint8_t *rdram, uint32_t model, const AimAnim &kind, PS2Runtime *runtime, const char *when)
    {
        static const bool s_on = std::getenv("PS2X_AIM_TRACE") != nullptr;
        const auto valid = [](uint32_t p) { return p >= 0x00100000u && p + 0x400u <= PS2_RAM_SIZE; };
        const uint32_t list = s_on && valid(model) ? vcsRead32(rdram, model + 0x18u) : 0u;
        const uint32_t bones = valid(list) ? vcsRead32(rdram, list + 0x10u) : 0u;
        if (!valid(bones))
            return;
        Turn4 all;
        float yaw[4] = {};
        for (uint32_t b = 0; b < 4u; ++b)
        {
            const uint32_t bone = vcsRead32(rdram, bones + b * 0x18u + 0x10u);
            Turn4 turn;
            if (valid(bone))
                std::memcpy(&turn, rdram + bone + 8u, 16);
            all = all * turn;
            yaw[b] = 57.29578f * std::atan2(2.0f * (all.w * all.z + all.x * all.y), 1.0f - 2.0f * (all.y * all.y + all.z * all.z));
        }
        std::string text;
        uint32_t anim = vcsRead32(rdram, list);
        for (int i = 0; i < 12 && valid(anim); ++i, anim = vcsRead32(rdram, anim))
        {
            const uint32_t number = vcsRead32(rdram, anim + 0x30u) & 0xFFFFu, tracks = vcsRead32(rdram, anim + 0x1Cu);
            char part[120];
            std::snprintf(part, sizeof(part), " | %x%s@%x f%x t%.3f a%.2f r%d", number, number == kind.number ? "*" : "", anim,
                          vcsRead32(rdram, anim + 8u) & 0xFFFFu, vcsReadF(rdram, anim + 0x28u), vcsReadF(rdram, anim + 0x10u),
                          valid(tracks) && vcsRead32(rdram, tracks + 0x14u) != 0u ? 1 : 0);
            text += part;
        }
        std::fprintf(stderr, "[aimtrace] v=%llu %s turn %.0f yaw %.0f %.0f %.0f %.0f%s\n",
                     (unsigned long long)runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed), when,
                     57.29578f * g_aimWalk.turn, yaw[0], yaw[1], yaw[2], yaw[3], text.c_str());
    }

    // RpAnimBlendClumpUpdateAnimations (model, step).
    PS2Runtime::RecompiledFunction g_vcsOrigUpdateAnims = nullptr;
    void vcsUpdateAnims(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t model = getRegU32(ctx, 4), returnPc = getRegU32(ctx, 31);
        const uint32_t ped = g_vcsFreeAim.held ? vcsPlayerPed(rdram) : 0u;
        if (ped != 0u && vcsRead32(rdram, ped + 0x50u) == model)
            storiesAimTrace(rdram, model, kVcsAimAnim, runtime, "drawn"); // as the last frame left it
        const bool ours = ped != 0u && vcsRead32(rdram, ped + 0x50u) == model;
        if (ours)
            runtime->eeScheduler().beginHostCall(); // whole: cut short, the turn below was missing for a frame
        g_vcsOrigUpdateAnims(rdram, ctx, runtime);
        if (ours)
            runtime->eeScheduler().endHostCall();
        if (ours && ctx->pc == returnPc)
        {
            storiesAimTrace(rdram, model, kVcsAimAnim, runtime, "before");
            storiesAimTurnSpine(rdram, model, kVcsAimAnim);
            storiesAimTrace(rdram, model, kVcsAimAnim, runtime, "after");
        }
    }

    float vcsAimHeading(const uint8_t *rdram)
    {
        const uint32_t cam = g_vcsFreeAim.pedCam;
        return std::atan2(-vcsReadF(rdram, cam + 0x10u), vcsReadF(rdram, cam + 0x14u));
    }

    PS2Runtime::RecompiledFunction g_vcsOrigPointGun = nullptr;
    void vcsPointGun(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ped = vcsPlayerPed(rdram);
        if (ped == 0u || getRegU32(ctx, 4) != ped + kVcsAimIk.ik || !g_vcsFreeAim.held)
            return g_vcsOrigPointGun(rdram, ctx, runtime);
        storiesPointGun(rdram, ctx, runtime, ped, kVcsAimAnim, kVcsAimIk, vcsAimHeading(rdram), g_vcsOrigPointGun);
    }

    bool vcsAimPose(const uint8_t *rdram, PS2Runtime *runtime)
    {
        if (!vcsAiming(rdram, runtime))
            return false;
        const uint32_t ped = vcsPlayerPed(rdram);
        const int slot = static_cast<int8_t>(rdram[ped + 0x789u]);
        if (static_cast<int8_t>(rdram[ped + 0xCC8u]) != slot)
            return false; // changing weapons: lower this one first
        if (aimPoseDropped(runtime, vcsRead32(rdram, ped + 0x8C4u), (vcsRead32(rdram, ped + 0xCCCu) & 0x00080000u) != 0u))
            return false;
        // CWeaponInfo::GetWeaponInfo (0x407120): 0x70 bytes each, flags first:
        // 0x40 = can be aimed, 0x80 = with one arm.
        const uint32_t type = vcsRead32(rdram, ped + 0x578u + static_cast<uint32_t>(slot) * 0x1Cu);
        const uint32_t table = vcsRead32(rdram, 0x00712770u);
        if (table < 0x00100000u || table + 8u > PS2_RAM_SIZE)
            return false;
        const uint32_t info = vcsRead32(rdram, table + 4u) + type * 0x70u;
        if (info < 0x00100000u || info + 0x70u > PS2_RAM_SIZE)
            return false;
        const uint32_t flags = vcsRead32(rdram, info);
        g_aimTwoHanded = (flags & 0x80u) == 0u;
        return (flags & 0x40u) != 0u;
    }

    // The invisible target, 0 when it is not what the player aims at.
    uint32_t vcsAimEntity(const uint8_t *rdram, uint32_t ped)
    {
        const uint32_t entity = vcsRead32(rdram, ped + 0xCF8u);
        const bool valid = entity >= 0x00100000u && entity + 0x40u <= PS2_RAM_SIZE &&
                           vcsRead32(rdram, ped + 0x820u) == entity && (vcsRead32(rdram, ped + 0xCCCu) & 0x00080000u) != 0u;
        return valid ? entity : 0u;
    }

    PS2Runtime::RecompiledFunction g_vcsOrigTargetHeld = nullptr, g_vcsOrigFreeAimTap = nullptr,
                                   g_vcsOrigWeaponCamera = nullptr, g_vcsOrigMoveAimEntity = nullptr,
                                   g_vcsOrigAimMarks = nullptr, g_vcsOrigAimRoots = nullptr,
                                   g_vcsOrigMouseCamera = nullptr, g_vcsOrigMoveGroup = nullptr,
                                   g_vcsOrigChangeWeapon = nullptr, g_vcsReapplyMoveAnims = nullptr;

    void vcsReturn(R5900Context *ctx, uint32_t value)
    {
        setReturnU32(ctx, value);
        ctx->pc = getRegU32(ctx, 31);
    }

    void vcsPlaceAimEntity(uint8_t *rdram)
    {
        if (const uint32_t entity = vcsAimEntity(rdram, vcsPlayerPed(rdram)))
            std::memcpy(rdram + entity + 0x30u, g_vcsFreeAim.posePoint, 12);
    }

    void vcsTargetHeld(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (vcsAimPose(rdram, runtime))
            return vcsReturn(ctx, 1u);
        g_vcsOrigTargetHeld(rdram, ctx, runtime);
    }

    void vcsFreeAimTap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (vcsAimPose(rdram, runtime))
            return vcsReturn(ctx, 1u);
        g_vcsOrigFreeAimTap(rdram, ctx, runtime);
    }

    // CCamera::SetNewPlayerWeaponMode: the lock-on camera from ProcessPlayerWeapon.
    void vcsWeaponCamera(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 31) == 0x0023699Cu && vcsAimPose(rdram, runtime))
            return vcsReturn(ctx, 0u);
        g_vcsOrigWeaponCamera(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction g_vcsOrigCamNoRain = nullptr;

    // CCullZones::CamNoRain. The rain itself also stays out of interiors that
    // only the time cycle marks (value +0x3378, e.g. the warehouse in
    // Boomshine Blowout), but the splashes on cars (0x143994) and the sound of
    // rain on a car (0x1B758C) ask for the zone flag alone.
    void vcsCamNoRain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = getRegU32(ctx, 31);
        if (ra == 0x00143994u || ra == 0x001B758Cu)
        {
            uint32_t timeCycle = 0;
            std::memcpy(&timeCycle, rdram + 0x00486838u, 4);
            float interior = 0.0f;
            if (timeCycle != 0u)
                std::memcpy(&interior, rdram + ((timeCycle + 0x3378u) & PS2_RAM_MASK), 4);
            if (interior > 0.0f)
                return vcsReturn(ctx, 1u);
        }
        g_vcsOrigCamNoRain(rdram, ctx, runtime);
    }

    // At the shooting range the mouse (and motion) turn the target around the
    // player like the other views, as far as the game's own step lets the stick
    // (up and down: 50 and 110 degrees from straight up).
    void vcsRangeAim(uint8_t *rdram, PS2Runtime *runtime)
    {
        float yaw = 0.0f, pitch = 0.0f;
        const uint32_t ped = vcsPlayerPed(rdram), entity = vcsAimEntity(rdram, ped);
        if (entity == 0u || !runtime->padBackend().consumeMouseLook(yaw, pitch) || (yaw == 0.0f && pitch == 0.0f))
            return;
        const float dx = vcsReadF(rdram, entity + 0x30u) - vcsReadF(rdram, ped + 0x30u),
                    dy = vcsReadF(rdram, entity + 0x34u) - vcsReadF(rdram, ped + 0x34u),
                    dz = vcsReadF(rdram, entity + 0x38u) - vcsReadF(rdram, ped + 0x38u);
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (!std::isfinite(distance) || distance < 0.5f)
            return;
        constexpr float kDegree = 3.14159265f / 180.0f;
        // Nor further round than 110 degrees from where the player stands facing.
        const float facing = std::atan2(vcsReadF(rdram, ped + 0x14u), vcsReadF(rdram, ped + 0x10u));
        const float aside = std::remainder(std::atan2(dy, dx) - facing, 360.0f * kDegree);
        const float heading = facing + std::clamp(aside - yaw, std::min(aside, -109.9f * kDegree), std::max(aside, 109.9f * kDegree));
        const float raised = std::asin(std::clamp(dz / distance, -1.0f, 1.0f));
        const float height = std::clamp(raised + pitch, std::min(raised, -19.9f * kDegree), std::max(raised, 39.9f * kDegree));
        const float point[3] = {vcsReadF(rdram, ped + 0x30u) + distance * std::cos(height) * std::cos(heading),
                                vcsReadF(rdram, ped + 0x34u) + distance * std::cos(height) * std::sin(heading),
                                vcsReadF(rdram, ped + 0x38u) + distance * std::sin(height)};
        std::memcpy(rdram + entity + 0x30u, point, sizeof(point));
    }

    // The step that moves the invisible target with the stick.
    void vcsMoveAimEntity(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!vcsAimPose(rdram, runtime))
        {
            if (vcsAtShootingRange(rdram))
                vcsRangeAim(rdram, runtime);
            return g_vcsOrigMoveAimEntity(rdram, ctx, runtime);
        }
        vcsPlaceAimEntity(rdram);
        vcsReturn(ctx, 0u);
    }

    void vcsAimMarks(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (vcsAimPose(rdram, runtime))
            return vcsReturn(ctx, 0u);
        g_vcsOrigAimMarks(rdram, ctx, runtime);
    }

    void vcsAimRoots(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (vcsAimPose(rdram, runtime))
            return vcsReturn(ctx, 0u);
        g_vcsOrigAimRoots(rdram, ctx, runtime);
    }

    // RtQuatRotate, from the step that turns the thighs (0x1F249C, 0x1F24BC).
    PS2Runtime::RecompiledFunction g_vcsOrigTurnBone = nullptr;
    void vcsTurnBone(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // (quaternion, axis, how; degrees)
    {
        const uint32_t returnPc = getRegU32(ctx, 31);
        if ((returnPc == 0x001F249Cu || returnPc == 0x001F24BCu) && footFacesCamera() && !vcsAiming(rdram, runtime))
            if (const uint32_t ped = vcsPlayerPed(rdram);
                ped != 0u && g_footTurn.thigh(rdram, vcsRead32(rdram, ped + 0x50u), getRegU32(ctx, 4), ctx->f[12] / 57.29578f,
                                              returnPc == 0x001F249Cu, 6u, 0xD9u))
                return vcsReturn(ctx, getRegU32(ctx, 4));
        g_vcsOrigTurnBone(rdram, ctx, runtime);
    }

    // CCam::Using3rdPersonMouseCam, asked by CPlayerPed::ProcessControl
    // (returns to 0x23141C; the walk that keeps facing the camera, taken
    // instead of the step that moves the target) and by the step that moves
    // the ped (0x1F21F4).
    void vcsMouseCamera(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t returnPc = getRegU32(ctx, 31);
        if ((returnPc == 0x0023141Cu || returnPc == 0x001F21F4u) && vcsAiming(rdram, runtime))
        {
            vcsPlaceAimEntity(rdram);
            return vcsReturn(ctx, 1u);
        }
        // The style of GTA III and Vice City: the on-foot camera (mode 4), nobody targeted.
        const uint32_t cam = getRegU32(ctx, 4), ped = vcsPlayerPed(rdram);
        if ((returnPc == 0x0023141Cu || returnPc == 0x001F21F4u) && ps2HostSettings().footCamera == kFootFaces && ped != 0u &&
            cam + 2u <= PS2_RAM_SIZE && static_cast<int16_t>(vcsRead32(rdram, cam & ~3u)) == 4 && vcsRead32(rdram, ped + 0x820u) == 0u)
        {
            if (returnPc == 0x0023141Cu)
                g_footFacesFrame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) + 1u;
            return vcsReturn(ctx, 1u);
        }
        g_vcsOrigMouseCamera(rdram, ctx, runtime);
    }

    // Picking another weapon does nothing while there is a target, or its
    // button is still held from one (0x486F78): it does not see ours.
    void vcsChangeWeapon(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ped = getRegU32(ctx, 4), returnPc = getRegU32(ctx, 31);
        const uint32_t target = ped != 0u && ped == vcsPlayerPed(rdram) && vcsAimPose(rdram, runtime)
                                    ? vcsAimEntity(rdram, ped) : 0u;
        if (target != 0u)
        {
            vcsWrite32(rdram, ped + 0x820u, 0u);
            vcsWrite32(rdram, 0x00486F78u, 0u);
        }
        g_vcsOrigChangeWeapon(rdram, ctx, runtime);
        if (target != 0u && ctx->pc == returnPc && vcsRead32(rdram, ped + 0x820u) == 0u)
            vcsWrite32(rdram, ped + 0x820u, target);
    }

    // The player's walking animations (ped +0x308; playerback is 0x35), and
    // the body's turn: after the step that faces the camera (0x2339D0).
    void vcsMoveGroup(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ped = getRegU32(ctx, 4);
        if (g_vcsReapplyMoveAnims != nullptr && ped != 0u && ped == vcsPlayerPed(rdram) &&
            runtime->padBackend().movingInput() && vcsAiming(rdram, runtime))
        {
            g_aimWalk.step(vcsReadF(rdram, ped + 0xCA8u), g_aimTwoHanded);
            if (vcsAimPose(rdram, runtime) && g_aimTwoHanded)
                storiesAimFreeLegs(rdram, vcsRead32(rdram, ped + 0x50u), kVcsAimAnim);
            if (const float heading = std::remainder(vcsAimHeading(rdram) + g_aimWalk.turn, 6.2831853f); std::isfinite(heading))
                for (uint32_t off : {0x8E0u, 0x8E4u})
                    std::memcpy(rdram + ped + off, &heading, 4);
            if (g_aimWalk.back)
            {
                if (vcsRead32(rdram, ped + 0x308u) == 0x35u)
                    return vcsReturn(ctx, 0u);
                vcsWrite32(rdram, ped + 0x308u, 0x35u);
                g_vcsReapplyMoveAnims(rdram, ctx, runtime); // (ped), returns to our caller
                return;
            }
        }
        else if (g_vcsReapplyMoveAnims != nullptr && ped != 0u && ped == vcsPlayerPed(rdram) && footFacesCamera() &&
                 runtime->padBackend().movingInput())
        {
            footStopping(0u, 0x35u, true);
            const int slot = static_cast<int8_t>(rdram[ped + 0x789u]);
            const uint32_t weapon = slot >= 0 ? vcsRead32(rdram, ped + 0x578u + static_cast<uint32_t>(slot) * 0x1Cu) : 0u;
            if (const uint32_t group = footSideSteps(vcsReadF(rdram, ped + 0xCA8u), 0x35u, weapon == 32u))
            {
                if (vcsRead32(rdram, ped + 0x308u) == group)
                    return vcsReturn(ctx, 0u);
                vcsWrite32(rdram, ped + 0x308u, group);
                g_vcsReapplyMoveAnims(rdram, ctx, runtime);
                return;
            }
        }
        else if (ped != 0u && ped == vcsPlayerPed(rdram) && footFacesCamera() && footStopping(vcsRead32(rdram, ped + 0x308u), 0x35u, false))
            return vcsReturn(ctx, 0u);
        g_vcsOrigMoveGroup(rdram, ctx, runtime);
    }

    // CPed::SetPointGunAt fades the walk out for two-handed guns: it asks for
    // each walking animation (returns to 0x1D0418) and finds none here.
    PS2Runtime::RecompiledFunction g_vcsOrigFindAnim = nullptr, g_vcsOrigFaceTarget = nullptr;
    void vcsFindAnim(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 31) == 0x001D0418u && getRegU32(ctx, 4) == vcsPlayerPed(rdram) &&
            runtime->padBackend().movingInput() && vcsAimPose(rdram, runtime))
            return vcsReturn(ctx, 0u);
        g_vcsOrigFindAnim(rdram, ctx, runtime);
    }

    // With a two-handed gun the game turns the player to the target.
    void vcsFaceTarget(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 4) == vcsPlayerPed(rdram) && vcsAimPose(rdram, runtime))
            return vcsReturn(ctx, 0u);
        g_vcsOrigFaceTarget(rdram, ctx, runtime);
    }

    // The way walked: (ped, heading) plus the stick's angle. The stick counts
    // from the camera, not from the turned body.
    PS2Runtime::RecompiledFunction g_vcsOrigWalkWay = nullptr;
    void vcsWalkWay(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t returnPc = getRegU32(ctx, 31);
        const float heading = ctx->f[12];
        const bool ours = returnPc == 0x001F2228u && getRegU32(ctx, 4) == vcsPlayerPed(rdram) && vcsAiming(rdram, runtime);
        if (ours)
            ctx->f[12] -= g_aimWalk.turn;
        g_vcsOrigWalkWay(rdram, ctx, runtime);
        if (ours && ctx->pc == returnPc)
            ctx->f[0] = g_aimWalk.walkedWay(ctx->f[0], heading);
    }

    // The ped's step from its walking animation (0x1F1D38, asks the above).
    PS2Runtime::RecompiledFunction g_vcsOrigWalkStep = nullptr;
    void vcsWalkStep(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ped = getRegU32(ctx, 4);
        if (ped == 0u || ped != vcsPlayerPed(rdram) || !vcsAiming(rdram, runtime))
            return g_vcsOrigWalkStep(rdram, ctx, runtime);
        g_aimWalk.walked = false;
        runtime->eeScheduler().beginHostCall(); // whole: the step is put right after it
        g_vcsOrigWalkStep(rdram, ctx, runtime);
        runtime->eeScheduler().endHostCall();
        g_aimWalk.moved(rdram, ped + 0x794u);
    }

    // The follow camera settles behind the front in the player's matrix (+0x10),
    // so our turn of the body swung the view round, half a degree a frame. It
    // sees the straight front while it runs.
    struct AimStraightFront
    {
        float turned[2], straight[2];
        void hide(uint8_t *rdram, uint32_t ped, float heading)
        {
            std::memcpy(turned, rdram + ped + 0x10u, 8);
            straight[0] = -std::sin(heading);
            straight[1] = std::cos(heading);
            std::memcpy(rdram + ped + 0x10u, straight, 8);
        }
        void show(uint8_t *rdram, uint32_t ped) const
        {
            if (std::memcmp(rdram + ped + 0x10u, straight, 8) == 0)
                std::memcpy(rdram + ped + 0x10u, turned, 8);
        }
    };

    // The camera takes the player's steps while aiming, or in the style of Vice
    // City (see lcsAimCarryCam).
    void vcsAimCarryCam(uint8_t *rdram, PS2Runtime *runtime, uint32_t cam)
    {
        static float s_at[3] = {};
        static bool s_known = false;
        const uint32_t ped = vcsPlayerPed(rdram);
        if (ped == 0u || cam < 0x00100000u || cam + 0x240u > PS2_RAM_SIZE || vcsRead32(rdram, cam + 0x70u) != ped)
        {
            s_known = false;
            return;
        }
        float at[3];
        std::memcpy(at, rdram + ped + 0x30u, 12);
        const float dx = at[0] - s_at[0], dy = at[1] - s_at[1];
        if (s_known && (vcsAiming(rdram, runtime) || footFacesCamera()) && dx * dx + dy * dy < 1.0f) // (not a teleport)
            for (uint32_t offset : {0x220u, 0x230u}) // where the mode was, for its next angle
            {
                const float moved[2] = {vcsReadF(rdram, cam + offset) + dx, vcsReadF(rdram, cam + offset + 4u) + dy};
                std::memcpy(rdram + cam + offset, moved, 8);
            }
        std::memcpy(s_at, at, 12);
        s_known = std::isfinite(at[0] + at[1]);
    }

    void vcsForgetVehicleView();

    void vcsFollowPedCam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // Last update's shoulder offset comes off first: the camera logic
        // must build on its own values.
        vcsFreeAimUndoOffset(rdram);
        vcsForgetVehicleView();
        const uint32_t cam = getRegU32(ctx, 4);
        vcsAimCarryCam(rdram, runtime, cam);
        // The camera follows the player's heading: not our turn of the body.
        const uint32_t ped = vcsPlayerPed(rdram);
        float turned = 0.0f, straight = 0.0f;
        AimStraightFront front;
        const bool hide = ped != 0u && std::abs(g_aimWalk.turn) > 0.001f && vcsAiming(rdram, runtime);
        if (hide)
        {
            turned = vcsReadF(rdram, ped + 0x8E0u);
            straight = std::remainder(turned - g_aimWalk.turn, 6.2831853f);
            ctx->f[12] -= g_aimWalk.turn; // the same, as the direction to settle behind
            std::memcpy(rdram + ped + 0x8E0u, &straight, 4);
            front.hide(rdram, ped, straight);
        }
        vcsRunCameraWithMouse(g_vcsOrigFollowPedCam, rdram, ctx, runtime);
        if (hide)
            front.show(rdram, ped);
        if (hide && vcsReadF(rdram, ped + 0x8E0u) == straight)
            std::memcpy(rdram + ped + 0x8E0u, &turned, 4);
        vcsFreeAimPedCam(rdram, runtime, cam);
    }

    // Vehicle cameras have no stick look on the PS2, so the mouse adds a view
    // offset instead (like GTA IV/V): only the RenderWare camera is rotated
    // about the vehicle (see vcsFrameUpdate), so game logic never sees it.
    // (Wrapping CCamera::Process is unreliable: thread switches inside it
    // resume past a wrapper.) The offset eases back behind the vehicle once
    // the mouse rests.
    struct VcsCarLook
    {
        float yaw = 0.0f, pitch = 0.0f; // radians; yaw positive = look right
        uint32_t idleUpdates = 0;
        uint32_t vehicleCam = 0;        // CCam of the last vehicle-camera update
        uint64_t vehicleFrame = 0;      // presented frame of that update
        // That update's view is still to be turned. A scripted shot uses the same
        // CCam: turning its first frame as well spoils the pan that starts from it.
        bool pending = false;
        uint32_t vehicle = 0;           // the one driven then; 0 once on foot
        VehicleSideView side;
        VehicleView view;
    };
    VcsCarLook g_vcsCarLook;
    void vcsForgetVehicleView() { g_vcsCarLook.vehicle = 0u; }

    // CCam vectors (Front +0x10, Source +0x20 / +0x50, Up +0x60) the look
    // offset rotated for this frame's rendering; put back before the next
    // camera update so the game's camera logic never builds on the offset.
    // The camera vectors (Front +0x10, Source +0x20, its copy +0x50, Up
    // +0x60) our rotation replaced, plus what we left there: the game's own
    // camera update must see its own values again, but only if it has not
    // rewritten them itself in the meantime (comparing the written bytes is
    // exact, unlike a frame-count guess which depends on how fast the host
    // presents relative to the game's camera updates).
    struct VcsCamBackup
    {
        uint32_t cam = 0;
        uint8_t original[0x60] = {};
        uint8_t written[0x60] = {};
    };
    VcsCamBackup g_vcsCamBackup[3];

    // The wall result the rotation applies one frame later: the pose the
    // camera should be pulled to (and, when there is no room beside the
    // vehicle, the overhead pose with its Front/Up). Measured on entry to the
    // next frame's rotation, i.e. after the game's own camera processing, so
    // a yield in the raycast costs nothing but the next frame's clamp.
    struct VcsCarWall
    {
        uint32_t cam = 0;
        uint64_t frame = 0;
        bool clamp = false;
        float position[3] = {};
        bool raised = false;
        float front[3] = {};
        float up[3] = {};
        // The position the rotation *would* use without the clamp, refreshed
        // every rotation. The wall ray must aim at this, not at the clamped
        // position: measuring to the clamped one made the ray miss (it is in
        // free space in front of the wall), so the clamp released and jumped
        // back on alternate frames.
        uint32_t desiredCam = 0;
        float desired[3] = {};
        float desiredFront[3] = {};
    };
    VcsCarWall g_vcsCarWall;

    // pIgnoreEntity (0x4CD184) has to be set around the raycast. A yield
    // inside the guest call skips our restore (EeDispatcherTransfer unwinds
    // this frame), so remember what to put back and re-assert it at the start
    // of the next camera hook - the game's own raycasts would otherwise keep
    // ignoring the player's vehicle.
    uint32_t g_vcsIgnoreSaved = 0u;
    bool g_vcsIgnoreDirty = false;

    void vcsCarLookRecoverIgnore(uint8_t *rdram)
    {
        if (g_vcsIgnoreDirty)
        {
            std::memcpy(rdram + 0x004CD184u, &g_vcsIgnoreSaved, 4);
            g_vcsIgnoreDirty = false;
        }
    }

    void vcsRotateVehicleCam(uint8_t *rdram, uint32_t cam, R5900Context *ctx, PS2Runtime *runtime);
    void vcsMeasureCarWall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam);

    void vcsRestoreCamBackups(uint8_t *rdram)
    {
        static FILE *s_log = []() -> FILE *
        {
            const char *path = std::getenv("PS2X_CARLOOK_DEBUG");
            return path ? std::fopen(path, "a") : nullptr;
        }();
        for (VcsCamBackup &backup : g_vcsCamBackup)
        {
            if (backup.cam == 0u)
                continue;
            const bool untouched =
                std::memcmp(rdram + backup.cam + 0x10u, backup.written, sizeof(backup.written)) == 0;
            if (s_log)
                std::fprintf(s_log, "f=%llu restore cam=0x%x %s\n",
                             (unsigned long long)g_ps2PresentedFrameCounter.load(std::memory_order_relaxed), backup.cam,
                             untouched ? "applied" : "skipped (the game rewrote them)");
            if (untouched)
                std::memcpy(rdram + backup.cam + 0x10u, backup.original, sizeof(backup.original));
            backup.cam = 0u;
        }
    }

    void vcsRotate(float v[3], const float axis[3], float angle)
    {
        // Rodrigues rotation about a unit axis.
        const float c = std::cos(angle), sn = std::sin(angle);
        const float dot = axis[0] * v[0] + axis[1] * v[1] + axis[2] * v[2];
        const float cross[3] = {axis[1] * v[2] - axis[2] * v[1], axis[2] * v[0] - axis[0] * v[2], axis[0] * v[1] - axis[1] * v[0]};
        for (int i = 0; i < 3; ++i)
            v[i] = v[i] * c + cross[i] * sn + axis[i] * dot * (1.0f - c);
    }

    void vcsFollowCarCam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        vcsCarLookRecoverIgnore(rdram);
        VcsCarLook &look = g_vcsCarLook;
        static FILE *s_log = []() -> FILE *
        {
            const char *path = std::getenv("PS2X_CARLOOK_DEBUG");
            return path ? std::fopen(path, "a") : nullptr;
        }();
        vcsRestoreCamBackups(rdram);
        const uint64_t now = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        const uint32_t vehicle = findPlayerVehicle(rdram);
        const int mode = vehicleCameraMode();
        if (now > look.vehicleFrame + 4u)
        {
            // A new vehicle-camera stretch starts straight; one that only paused goes
            // on as it was, unless the camera would centre itself anyway.
            if (mode == kCameraCentres || mode == kCameraFixed || vehicle == 0u || vehicle != look.vehicle)
            {
                look.yaw = look.pitch = 0.0f;
                look.view.restart();
            }
            look.view.known = false;
        }
        look.vehicle = vehicle;
        look.vehicleCam = getRegU32(ctx, 4);
        look.vehicleFrame = now;
        look.pending = true;
        float yaw = 0.0f, pitch = 0.0f;
        const bool captured = runtime->padBackend().consumeMouseLook(yaw, pitch);
        const bool sideViews = vcsVehicleHasSideViews(rdram, vehicle);
        if (look.side.update(runtime->padBackend(), sideViews, look.yaw, look.pitch, look.idleUpdates))
            ; // the game's own side view
        else if (mode == kCameraFixed)
            look.yaw = look.pitch = 0.0f;
        else if (captured && (yaw != 0.0f || pitch != 0.0f))
        {
            look.yaw = std::remainder(look.yaw + yaw, 6.2831853f);
            look.pitch = std::clamp(look.pitch + pitch, -0.6f, 0.9f);
            look.idleUpdates = 0;
            look.view.mouseMoved();
        }
        else if (++look.idleUpdates > 45u && mode == kCameraCentres) // ~1.5 s at the game's 30 Hz
        {
            look.yaw *= 0.9f;
            look.pitch *= 0.9f;
        }
        if (mode == kCameraCentres && std::fabs(look.yaw) < 1.0e-3f && std::fabs(look.pitch) < 1.0e-3f)
            look.yaw = look.pitch = 0.0f;
        runtime->padBackend().setVehicleLook(look.yaw, sideViews && !vcsVehicleHasOwnGun(rdram, vehicle));
        if (s_log)
            std::fprintf(s_log, "f=%llu followCarCam cam=0x%x yaw=%.3f pitch=%.3f side=%d fire=%d heading=%.3f\n",
                         (unsigned long long)now, getRegU32(ctx, 4), look.yaw, look.pitch, look.side.active ? 1 : 0,
                         runtime->padBackend().sideFire(), look.view.heading);
        g_vcsOrigFollowCarCam(rdram, ctx, runtime);
    }

    // CCamera::Process calls CCam::Process (0x294540) on the active camera,
    // which runs the vehicle camera and then rewrites Front / Source, and
    // then 0x2A2ED0 on the same camera; on entry to that, the vehicle
    // camera's result is final and TheCamera is not built from it yet.
    PS2Runtime::RecompiledFunction g_vcsOrigAfterCamProcess = nullptr;
    void vcsPushFrameCamera(const uint8_t *rdram); // after the camera reader below

    void vcsFreeAimOffsetCam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam);
    void vcsFreeAimMeasure(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam);

    void vcsAfterCamProcess(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        vcsCarLookRecoverIgnore(rdram);
        const uint32_t cam = getRegU32(ctx, 4);
        static FILE *s_log = []() -> FILE *
        {
            const char *path = std::getenv("PS2X_CARLOOK_DEBUG");
            return path ? std::fopen(path, "a") : nullptr;
        }();
        if (s_log)
            std::fprintf(s_log, "f=%llu afterCamProcess cam=0x%x vehicleCam=0x%x vehicleFrame=%llu\n",
                         (unsigned long long)g_ps2PresentedFrameCounter.load(std::memory_order_relaxed), cam,
                         g_vcsCarLook.vehicleCam, (unsigned long long)g_vcsCarLook.vehicleFrame);
        const bool rotated = std::exchange(g_vcsCarLook.pending, false) && cam == g_vcsCarLook.vehicleCam;
        if (rotated)
        {
            const uint32_t target = cam + 0x80u <= PS2_RAM_SIZE ? vcsRead32(rdram, cam + 0x70u) : 0u;
            if (target >= 0x00100000u && target + 0x40u <= PS2_RAM_SIZE)
                g_vcsCarLook.view.update(reinterpret_cast<const float *>(rdram + cam + 0x10u),
                                         reinterpret_cast<const float *>(rdram + cam + 0x20u),
                                         reinterpret_cast<const float *>(rdram + target + 0x30u), g_vcsCarLook.side.active,
                                         g_vcsCarLook.yaw, g_vcsCarLook.pitch);
            vcsRotateVehicleCam(rdram, cam, ctx, runtime);
        }
        const bool aiming = std::exchange(g_vcsFreeAim.pending, false) && !rotated && cam != 0u &&
                            cam == g_vcsFreeAim.pedCam && g_vcsFreeAim.blend > 0.0f;
        if (aiming)
            vcsFreeAimOffsetCam(rdram, ctx, runtime, cam);
        // The game's own processing builds TheCamera (and the RenderWare
        // camera) from the rotated vectors; only after it may the wall
        // raycast run (a guest call that can yield and unwind this frame).
        g_vcsOrigAfterCamProcess(rdram, ctx, runtime);
        ps2InterpEvent('P');
        // The camera this frame will be drawn with, stamped into the game's
        // VIF1 stream order so the display copy can find it (interpolation).
        vcsPushFrameCamera(rdram);
        if (rotated)
            vcsMeasureCarWall(rdram, ctx, runtime, cam);
        if (aiming && g_vcsFreeAim.held)
            vcsFreeAimMeasure(rdram, ctx, runtime, cam);
        else if (!g_vcsFreeAim.held)
            g_vcsFreeAim.aimValid = false;
    }

    // The main RenderWare camera and the FOV state (see vcsSetViewWindow).
    struct VcsFov
    {
        uint32_t camera = 0;
        float gameX = 0.0f, gameY = 0.0f; // the game's last request
        float appliedFov = 70.0f;
    };
    VcsFov g_vcsFov;

    // The last view window the game asked for, kept for the per-frame camera
    // publish: the window changes only when the FOV does, so the camera is read
    // every frame but the window only when it is re-issued.
    float g_vcsViewWindowX = 0.0f;
    float g_vcsViewWindowY = 0.0f;

    // Applies the look offset to the vehicle camera's result (CCam Front
    // +0x10, Source +0x20 and copy +0x50, Up +0x60), as the game's own look
    // left / right does: TheCamera, the RenderWare camera and everything
    // derived from them (culling, sky, water) follow consistently. (Rotating
    // only the RenderWare frame left the sky projecting its horizon with
    // the unrotated camera: grey sky, missing world.) The unrotated result is
    // put back before the next update, so the camera logic never builds on
    // the offset.
    // CWorld::ProcessLineOfSight(p1, p2, colPoint&, entity*&, buildings,
    // vehicles, peds, objects, dummies, ignoreSeeThrough, ignoreSomeObjects,
    // ...) (0x1908C0, as the vehicle camera calls it; ignores the entity at
    // CWorld::pIgnoreEntity, 0x4CD184). Called from a hook on the game
    // thread with a scratch stack frame; true and the hit point when blocked.
    PS2Runtime::RecompiledFunction g_vcsOrigLineOfSight = nullptr; // the game's, under vcsLineOfSightHook

    bool vcsLineOfSightBlocked(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const float from[3], const float to[3],
                               uint32_t ignoreEntity, float hit[3], bool peds = false)
    {
        // The original, not our hook (installed over 0x1908C0 at startup).
        PS2Runtime::RecompiledFunction s_lineOfSight =
            g_vcsOrigLineOfSight ? g_vcsOrigLineOfSight : runtime->lookupFunction(0x001908C0u);
        if (!s_lineOfSight)
            return false;
        const R5900Context saved = *ctx;
        const uint32_t sp = (getRegU32(ctx, 29) - 0x100u) & ~0xFu;
        uint32_t oldIgnore = 0;
        std::memcpy(&oldIgnore, rdram + 0x004CD184u, 4);
        std::memcpy(rdram + 0x004CD184u, &ignoreEntity, 4);
        g_vcsIgnoreSaved = oldIgnore;
        g_vcsIgnoreDirty = true;
        std::memset(rdram + sp, 0, 0xC0u);
        std::memcpy(rdram + sp + 0x40u, from, 12);
        std::memcpy(rdram + sp + 0x50u, to, 12);
        const uint32_t one = 1u;
        std::memcpy(rdram + sp + 0x08u, &one, 4); // ignoreSeeThrough
        std::memcpy(rdram + sp + 0x10u, &one, 4); // ignoreSomeObjects
        SET_GPR_U32(ctx, 29, sp);
        SET_GPR_U32(ctx, 4, sp + 0x40u);
        SET_GPR_U32(ctx, 5, sp + 0x50u);
        SET_GPR_U32(ctx, 6, sp + 0x60u); // CColPoint
        SET_GPR_U32(ctx, 7, sp + 0xA0u); // CEntity *
        SET_GPR_U32(ctx, 8, 1u);         // buildings
        SET_GPR_U32(ctx, 9, 1u);         // vehicles
        SET_GPR_U32(ctx, 10, peds ? 1u : 0u); // peds
        SET_GPR_U32(ctx, 11, 1u);        // objects
        // Whole: cut short by a scheduler checkpoint it gave no hit, or one at
        // 0,0,0, for a frame (the raised gun and the walls behind the camera).
        runtime->eeScheduler().beginHostCall();
        s_lineOfSight(rdram, ctx, runtime);
        runtime->eeScheduler().endHostCall();
        const bool blocked = (getRegU32(ctx, 2) & 0xFFu) != 0u;
        if (blocked)
            std::memcpy(hit, rdram + sp + 0x60u, 12);
        std::memcpy(rdram + 0x004CD184u, &oldIgnore, 4);
        g_vcsIgnoreDirty = false;
        *ctx = saved;
        return blocked && std::isfinite(hit[0] + hit[1] + hit[2]);
    }

    void vcsRotateVehicleCam(uint8_t *rdram, uint32_t cam, R5900Context *ctx, PS2Runtime *runtime)
    {
        VcsCarLook &look = g_vcsCarLook;
        static FILE *s_log = []() -> FILE *
        {
            const char *path = std::getenv("PS2X_CARLOOK_DEBUG");
            return path ? std::fopen(path, "a") : nullptr;
        }();
        const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        if (look.yaw == 0.0f && look.pitch == 0.0f)
        {
            if (s_log)
                std::fprintf(s_log, "f=%llu rotate skipped (no offset)\n", (unsigned long long)frame);
            return;
        }
        uint32_t target = 0;
        if (cam < 0x00100000u || cam + 0x80u > PS2_RAM_SIZE)
            return;
        std::memcpy(&target, rdram + cam + 0x70u, 4);
        if (target < 0x00100000u || target + 0x40u > PS2_RAM_SIZE)
            return;
        float *c = reinterpret_cast<float *>(rdram + cam);
        float pivot[3];
        std::memcpy(pivot, rdram + target + 0x30u, 12);
        const float *front = c + 4, *source = c + 8;
        const float offset0[3] = {source[0] - pivot[0], source[1] - pivot[1], source[2] - pivot[2]};
        float pitchAxis[3] = {front[1], -front[0], 0.0f}; // horizontal, to the right of Front
        const float axisLength = std::sqrt(pitchAxis[0] * pitchAxis[0] + pitchAxis[1] * pitchAxis[1]);
        if (!std::isfinite(axisLength) || axisLength < 1.0e-4f || !std::isfinite(offset0[0] + offset0[1] + offset0[2]))
            return;
        pitchAxis[0] /= axisLength;
        pitchAxis[1] /= axisLength;
        const float zAxis[3] = {0.0f, 0.0f, 1.0f};
        // Pitch about the horizontal right axis, then yaw about Z (Z up:
        // looking right is clockwise seen from above).
        auto rotate = [&](float v[3], float pitch)
        {
            vcsRotate(v, pitchAxis, pitch);
            vcsRotate(v, zAxis, -look.yaw);
        };

        // Looking up swings the camera down around the vehicle: stop it at
        // the ground (taken as a little below the vehicle's centre).
        // The entity's origin sits on the road for a vehicle, so the floor
        // must be *above* it: 0.3 below put the camera under the road (the
        // green plane seen from underneath when looking up near the ground).
        constexpr float kGroundAbovePivot = 0.25f;
        auto cameraZ = [&](float pitch)
        {
            float o[3] = {offset0[0], offset0[1], offset0[2]};
            rotate(o, pitch);
            return pivot[2] + o[2];
        };
        const float floorZ = pivot[2] + kGroundAbovePivot;
        if (look.pitch > 0.0f && cameraZ(look.pitch) < floorZ)
        {
            float lo = 0.0f, hi = look.pitch;
            if (cameraZ(0.0f) < floorZ)
                hi = 0.0f;
            for (int iteration = 0; iteration < 16 && hi > 0.0f; ++iteration)
            {
                const float mid = 0.5f * (lo + hi);
                (cameraZ(mid) < floorZ ? hi : lo) = mid;
            }
            look.pitch = lo; // further "up" movement stops here instead of piling up
        }

        VcsCamBackup &backup = g_vcsCamBackup[0];
        backup.cam = cam;
        std::memcpy(backup.original, rdram + cam + 0x10u, sizeof(backup.original));
        for (uint32_t off : {0x10u, 0x60u}) // Front, Up
        {
            float *v = c + off / 4u;
            float r[3] = {v[0], v[1], v[2]};
            rotate(r, look.pitch);
            std::memcpy(v, r, sizeof(r));
        }
        for (uint32_t off : {0x20u, 0x50u}) // Source and its copy: about the pivot
        {
            float *v = c + off / 4u;
            float o[3] = {v[0] - pivot[0], v[1] - pivot[1], v[2] - pivot[2]};
            rotate(o, look.pitch);
            for (int i = 0; i < 3; ++i)
                v[i] = pivot[i] + o[i];
        }

        std::memcpy(g_vcsCarWall.desired, c + 8, sizeof(g_vcsCarWall.desired));
        std::memcpy(g_vcsCarWall.desiredFront, c + 4, sizeof(g_vcsCarWall.desiredFront));
        g_vcsCarWall.desiredCam = cam;
        // The game's own wall check ran before the offset: swinging the
        // camera around could put it inside a wall. The correction for that
        // is measured *after* the game's camera processing - see
        // vcsMeasureCarWall - and applied here one frame later. It must not
        // be measured here: the raycast is a guest call, and one that yields
        // (the scheduler's EeDispatcherTransfer) unwinds this host frame,
        // which skipped the game's own 0x2A2ED0 body below it and left the
        // camera state culled (the vehicle "world flickering" bug).
        // PS2X_CARLOOK_WALLS=0 turns the whole wall stop off.
        static const bool s_wallCheck = []()
        {
            const char *env = std::getenv("PS2X_CARLOOK_WALLS");
            return env == nullptr || std::atoi(env) != 0;
        }();
        if (s_wallCheck && g_vcsCarWall.clamp && g_vcsCarWall.cam == cam)
        {
            for (uint32_t off : {0x20u, 0x50u})
                std::memcpy(c + off / 4u, g_vcsCarWall.position, sizeof(g_vcsCarWall.position));
            if (g_vcsCarWall.raised)
            {
                std::memcpy(c + 4, g_vcsCarWall.front, sizeof(g_vcsCarWall.front));
                std::memcpy(c + 0x60 / 4u, g_vcsCarWall.up, sizeof(g_vcsCarWall.up));
            }
        }
        // What we leave behind, so the next camera update can tell whether the
        // game has rewritten these fields itself.
        std::memcpy(backup.written, rdram + cam + 0x10u, sizeof(backup.written));
        if (s_log)
            std::fprintf(s_log, "f=%llu rotate cam=0x%x yaw=%.3f pitch=%.3f clamp=%d pos=(%.2f,%.2f,%.2f)\n",
                         (unsigned long long)frame, cam, look.yaw, look.pitch,
                         (s_wallCheck && g_vcsCarWall.clamp && g_vcsCarWall.cam == cam) ? 1 : 0, c[8], c[9], c[10]);
    }

    void vcsMeasureCarWall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam)
    {
        VcsCarLook &look = g_vcsCarLook;
        VcsCarWall &wall = g_vcsCarWall;
        // The previous clamp stands until this measurement completes: the
        // raycast below is a guest call that can yield (EeDispatcherTransfer
        // unwinds this frame), and clearing first made the clamp alternate
        // on and off frame by frame - the camera popped in and out of the
        // wall while looking sideways (the vehicle flicker).
        wall.cam = cam;
        wall.frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        static const bool s_wallCheck = []()
        {
            const char *env = std::getenv("PS2X_CARLOOK_WALLS");
            return env == nullptr || std::atoi(env) != 0;
        }();
        static FILE *s_log = []() -> FILE *
        {
            const char *path = std::getenv("PS2X_CARLOOK_DEBUG");
            return path ? std::fopen(path, "a") : nullptr;
        }();
        if (!s_wallCheck || (look.yaw == 0.0f && look.pitch == 0.0f))
        {
            wall.clamp = false;
            wall.raised = false;
            return;
        }
        if (cam < 0x00100000u || cam + 0x80u > PS2_RAM_SIZE)
            return;
        uint32_t target = 0;
        std::memcpy(&target, rdram + cam + 0x70u, 4);
        if (target < 0x00100000u || target + 0x40u > PS2_RAM_SIZE)
            return;
        float *c = reinterpret_cast<float *>(rdram + cam);
        float pivot[3];
        std::memcpy(pivot, rdram + target + 0x30u, 12);
        float hit[3];
        const float *camera = (wall.desiredCam == cam) ? wall.desired : c + 8;
        if (s_log)
            std::fprintf(s_log, "f=%llu measure desired=(%.2f,%.2f,%.2f) rendered=(%.2f,%.2f,%.2f) pivot=(%.2f,%.2f,%.2f)\n",
                         (unsigned long long)wall.frame, camera[0], camera[1], camera[2], c[8], c[9], c[10], pivot[0],
                         pivot[1], pivot[2]);
        if (!vcsLineOfSightBlocked(rdram, ctx, runtime, pivot, camera, target, hit))
        {
            wall.clamp = false; // measured clear
            wall.raised = false;
            return;
        }
        if (s_log)
            std::fprintf(s_log, "f=%llu LOS blocked hit=(%.2f,%.2f,%.2f)\n",
                         (unsigned long long)wall.frame, hit[0], hit[1], hit[2]);
        // A hit behind the vehicle, or far past the camera, is not a wall the
        // camera should be pulled in front of: ignore it rather than move the
        // camera somewhere arbitrary.
        const float toCam[3] = {camera[0] - pivot[0], camera[1] - pivot[1], camera[2] - pivot[2]};
        const float toHit[3] = {hit[0] - pivot[0], hit[1] - pivot[1], hit[2] - pivot[2]};
        const float camLen2 = toCam[0] * toCam[0] + toCam[1] * toCam[1] + toCam[2] * toCam[2];
        const float along = toCam[0] * toHit[0] + toCam[1] * toHit[1] + toCam[2] * toHit[2];
        if (camLen2 <= 1.0e-6f || along < 0.0f || along > camLen2 * 1.25f)
        {
            wall.clamp = false;
            wall.raised = false;
            return;
        }
        float toPivot[3] = {pivot[0] - hit[0], pivot[1] - hit[1], pivot[2] - hit[2]};
        const float length = std::sqrt(toPivot[0] * toPivot[0] + toPivot[1] * toPivot[1] + toPivot[2] * toPivot[2]);
        constexpr float kWallGap = 0.8f;
        const float pull = length > kWallGap ? kWallGap / length : 0.0f;
        float position[3];
        for (int i = 0; i < 3; ++i)
            position[i] = hit[i] + toPivot[i] * pull;
        // Publish the pull now: the ceiling raycast below can yield, and the
        // clamp must survive that.
        std::memcpy(wall.position, position, sizeof(position));
        wall.raised = false;
        wall.clamp = true;
        // Too little room (a wall right beside the vehicle): rise above the
        // vehicle and look down at it instead of ending up inside it - unless
        // that is blocked too (a low ceiling).
        constexpr float kMinDistance = 3.0f; // nearer than this the camera would be in a car's body
        const float dx = position[0] - pivot[0], dy = position[1] - pivot[1], dz = position[2] - pivot[2];
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (distance < kMinDistance)
        {
            float raised[3] = {position[0], position[1], position[2] + (kMinDistance - distance) * 1.2f};
            float ceiling[3];
            if (!vcsLineOfSightBlocked(rdram, ctx, runtime, pivot, raised, target, ceiling))
            {
                std::memcpy(position, raised, sizeof(position));
                const float lookAt[3] = {pivot[0], pivot[1], pivot[2] + 0.3f};
                float f[3] = {lookAt[0] - position[0], lookAt[1] - position[1], lookAt[2] - position[2]};
                const float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
                if (fl > 1.0e-3f)
                {
                    for (float &x : f)
                        x /= fl;
                    blendTowards(f, wall.desiredFront, kMinDistance - distance);
                    // Up: world Z made perpendicular to Front.
                    float u[3] = {-f[2] * f[0], -f[2] * f[1], 1.0f - f[2] * f[2]};
                    const float ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
                    if (ul > 1.0e-3f)
                    {
                        std::memcpy(wall.front, f, sizeof(f));
                        for (int i = 0; i < 3; ++i)
                            wall.up[i] = u[i] / ul;
                        std::memcpy(wall.position, position, sizeof(position));
                        wall.raised = true;
                    }
                }
            }
        }
    }

    // Field of view: RwCameraSetViewWindow(camera, &viewWindow) (0x18F2D8;
    // view window = tan(FOV / 2) wide, at camera + 0x60) gets the game's
    // request scaled by settings FOV / 70, so zooms keep their relative
    // changes (cutscenes are left as they are). The game only sets it when its FOV changes:
    // the last request is kept to re-apply a new setting.
    PS2Runtime::RecompiledFunction g_vcsOrigSetViewWindow = nullptr;

    // Cutscenes keep the original framing: TheCamera.Cams[0].Mode
    // (0x6F4540) is MODE_FLYBY (17) while one plays (4 = on foot).
    // The game's own widescreen option follows the port's aspect setting
    // (16:9 turns it on, 4:3 / Stretch turn it off), so the owner does not
    // have to set both.
    //
    // The option itself lives at *(0x48F3D0) + 0x30 (32-bit: 0 = 4:3,
    // 1 = 16:9). Writing it is exactly what the in-game Display Options
    // toggle does (menu setter 0x2AF660); everything else follows from it
    // live, every frame:
    //  - the 2D/HUD aspect 0x487488 (1.33333 / 1.77778, forced to 1.66667
    //    while a cutscene plays) by 0x2653F0,
    //  - the 3D camera half-FOV pair at CCam + 0x60 / + 0x64 (tan(FOV/2)
    //    and tan(FOV/2) / aspect) and the renderer aspect 0x742AC4,
    //  - the HUD layout scale (0.85 for 4:3, 0.68 for 16:9),
    //  - the frontend's "Widescreen On/Off" text.
    // The pointer is allocated at boot, so re-read it each frame and skip
    // until it is valid. The display-config bit 0x20 of 0x6F2889 /
    // 0x6F288D / 0x6F2A49 / 0x6F2A4D is only written by the game at
    // toggle time, so the port keeps replicating it.
    // PS2X_WIDESCREEN_FLAG=<hex[,hex]> overrides those addresses for
    // testing; 0 writes nothing.
    void vcsApplyWidescreen(uint8_t *rdram)
    {
        static const std::vector<uint32_t> s_bits = []()
        {
            std::vector<uint32_t> flags;
            if (const char *env = std::getenv("PS2X_WIDESCREEN_FLAG"))
            {
                const std::string text(env);
                size_t start = 0;
                while (start < text.size())
                {
                    const size_t comma = text.find(',', start);
                    const std::string part = text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                    if (!part.empty())
                        flags.push_back(static_cast<uint32_t>(std::strtoul(part.c_str(), nullptr, 16)));
                    if (comma == std::string::npos)
                        break;
                    start = comma + 1;
                }
                return flags;
            }
            return std::vector<uint32_t>{0x006F2889u, 0x006F288Du, 0x006F2A49u, 0x006F2A4Du};
        }();
        const bool widescreen = ps2HostSettings().aspect == PS2HostSettings::Aspect::Widescreen;

        // The game's own option state. This is the single source everything
        // else is derived from, so writing it is the whole job; the derived
        // values (0x487488, 0x742AC4, the camera FOV pair, the HUD scale)
        // must not be written - the game recomputes them every frame and
        // would fight us (and cutscenes use their own 1.66667).
        uint32_t option = 0;
        std::memcpy(&option, rdram + 0x0048F3D0u, sizeof(option));
        if (option >= 0x00100000u && static_cast<size_t>(option) + 0x34u <= PS2_RAM_SIZE)
        {
            const uint32_t value = widescreen ? 1u : 0u;
            uint32_t current = 0;
            std::memcpy(&current, rdram + option + 0x30u, sizeof(current));
            if (current != value)
            {
                std::memcpy(rdram + option + 0x30u, &value, sizeof(value));
                if (std::getenv("PS2X_WIDESCREEN_LOG") != nullptr)
                    std::cerr << "[ws] game option at 0x" << std::hex << (option + 0x30u) << std::dec
                              << " = " << value << std::endl;
            }
        }
        for (const uint32_t addr : s_bits)
        {
            if (addr < 0x00100000u || static_cast<size_t>(addr) + 1u > PS2_RAM_SIZE)
                continue;
            const uint8_t value =
                widescreen ? static_cast<uint8_t>(rdram[addr] & ~0x20u) : static_cast<uint8_t>(rdram[addr] | 0x20u);
            if (rdram[addr] != value)
                rdram[addr] = value;
        }
        // Nudge the game's own "video settings changed" apply once per
        // setting change (the frontend toggle sets these two flags), so the
        // display state is re-read even if some path only looks on change.
        static int s_lastWidescreen = -1;
        const int wanted = widescreen ? 1 : 0;
        if (wanted != s_lastWidescreen)
        {
            s_lastWidescreen = wanted;
            const uint32_t one = 1u;
            if (static_cast<size_t>(0x00487480u) + 4u <= PS2_RAM_SIZE)
                std::memcpy(rdram + 0x00487480u, &one, 4);
            if (static_cast<size_t>(0x0048A1DCu) + 4u <= PS2_RAM_SIZE)
                std::memcpy(rdram + 0x0048A1DCu, &one, 4);
        }
    }

    bool vcsCutsceneCamera(const uint8_t *rdram)
    {
        uint16_t mode = 0;
        std::memcpy(&mode, rdram + 0x006F4540u, sizeof(mode));
        return mode == 17u;
    }

    float vcsFovSetting(const uint8_t *rdram)
    {
        // Always the game's own value now: the port used to scale the view
        // window to a host FOV slider, but the game has its own swappable FOVs
        // and overriding them only fought them. Kept as the identity so the
        // hook below stays inert rather than being ripped out.
        (void)rdram;
        return 70.0f;
    }

    // The camera, as the reprojection pass needs it: orientation (+0x78/+0x7C),
    // position (+0x20) and the view window (tan(halfFov) wide). Published here
    // because this hook runs every frame with the camera in hand, after the
    // game has updated it.
    Ps2CameraState vcsReadCamera(const uint8_t *rdram, float viewX, float viewY);
    // Liberty City's camera, the same idea on its own fields. The mouse-look
    // work established Cams[0] at 0x0043BE10 with the front vector at +0x1C0
    // and up at +0x1F0; the CCam's source is its first member. Set by
    // applyGtaLcsUs. Without this the runtime kept reading Vice City's address
    // (0x6F4540) and got nothing usable, so LCS had no camera at all: no
    // view-rate counter and no interpolation input.
    bool g_lcsCamera = false;

    Ps2CameraState lcsReadCamera(const uint8_t *rdram)
    {
        constexpr uint32_t kActiveCam = 0x0043BE10u; // TheCamera.Cams[0]
        Ps2CameraState state;
        std::memcpy(state.pos, rdram + kActiveCam + 0x000u, 12);
        std::memcpy(state.front, rdram + kActiveCam + 0x1C0u, 12);
        std::memcpy(state.up, rdram + kActiveCam + 0x1F0u, 12);
        // The view's half-angle tangents: the view window of the RenderWare
        // camera (*(TheCamera 0x43BBF0 + 0xBA0) + 0x60; 0.7 / 0.525 at 4:3),
        // scaled by a measured 1.27: unscaled, frame interpolation moved the
        // picture 27% too far per step on a steady turn (PS2X_HOST_RING, native
        // 30 fps: even 1.8 px steps against 1.42 px of real motion).
        state.viewX = 0.889f;
        state.viewY = 0.667f;
        if (const uint32_t rw = vcsRead32(rdram, 0x0043BBF0u + 0xBA0u) & PS2_RAM_MASK; rw >= 0x00100000u && rw + 0x68u <= PS2_RAM_SIZE)
        {
            float window[2];
            std::memcpy(window, rdram + rw + 0x60u, sizeof(window));
            if (window[0] > 0.01f && window[0] < 10.0f && window[1] > 0.01f && window[1] < 10.0f)
            {
                state.viewX = window[0] * 1.27f;
                state.viewY = window[1] * 1.27f;
            }
        }
        const auto len3 = [](const float v[3])
        { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
        const auto finite3 = [](const float v[3])
        { return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]); };
        const auto unit = [&](const float v[3]) { return std::fabs(len3(v) - 1.0f) < 0.05f; };
        state.valid = finite3(state.front) && finite3(state.pos) && finite3(state.up) && unit(state.front) &&
                      unit(state.up) && len3(state.pos) > 0.01f;
        return state;
    }

    void vcsLogCamera(const Ps2CameraState &state);

    void vcsPublishCamera(const uint8_t *rdram, float viewX, float viewY)
    {
        const Ps2CameraState state = vcsReadCamera(rdram, viewX, viewY);
        g_ps2Camera = state;
        g_ps2CameraFrame.store(g_ps2PresentedFrameCounter.load(std::memory_order_relaxed), std::memory_order_relaxed);
        vcsLogCamera(state);
    }

    void vcsPushFrameCamera(const uint8_t *rdram)
    {
        const Ps2CameraState state = vcsReadCamera(rdram, g_vcsViewWindowX, g_vcsViewWindowY);
        if (state.valid)
            ps2CameraStreamPush(state);
    }

    Ps2CameraState vcsReadCamera(const uint8_t *rdram, float viewX, float viewY)
    {
        // TheCamera.Cams[0]: Front +0x10, Source +0x20, Up +0x60. Fixed address,
        // the same camera the vehicle look rotates, so these are offsets the port
        // already relies on. (The first attempt read +0x78/+0x7C off the
        // RenderWare camera - a change detector reading 2000, not an angle - and
        // a +0x20 that was not a world position; the camera log caught both.)
        constexpr uint32_t kActiveCam = 0x006F4540u;
        Ps2CameraState state;
        std::memcpy(state.front, rdram + kActiveCam + 0x10u, 12);
        std::memcpy(state.pos, rdram + kActiveCam + 0x20u, 12);
        std::memcpy(state.up, rdram + kActiveCam + 0x60u, 12);
        state.viewX = viewX;
        state.viewY = viewY;
        const auto len3 = [](const float v[3])
        { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
        const auto finite3 = [](const float v[3])
        { return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]); };
        // Before the game builds a camera the CCam is all zeros: a unit -Z front
        // with a zero position. A real camera has a unit basis, is not at the
        // world origin, and has been given a view window (the intro is a cutscene
        // with no main camera at all).
        const auto unit = [&](const float v[3]) { return std::fabs(len3(v) - 1.0f) < 0.05f; };
        state.valid = finite3(state.front) && finite3(state.pos) && finite3(state.up) && unit(state.front) &&
                      unit(state.up) && len3(state.pos) > 0.01f && std::isfinite(viewX) && viewX > 0.0f;
        return state;
    }

    void vcsLogCamera(const Ps2CameraState &state)
    {
        const auto len3 = [](const float v[3])
        { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
        // PS2X_CAMERA_LOG=1: write the camera each frame to cameralog.txt next to
        // the executable. A file rather than stderr because the Windows build
        // has no console, and this is the data the reprojection pass is built
        // on - worth eyeballing (alpha should swing when the view turns, pos
        // when the camera moves) before trusting the warp.
        static const bool s_log = std::getenv("PS2X_CAMERA_LOG") != nullptr;
        if (s_log)
        {
            static FILE *s_file = []()
            {
                const std::filesystem::path path = ps2ExecutableDirectory() / "cameralog.txt";
                return std::fopen(path.string().c_str(), "w");
            }();
            static int s_n = 0;
            if (s_file && (s_n < 30 || (s_n % 30) == 0))
            {
                std::fprintf(s_file,
                             "n=%d frame=%llu front=(%.4f,%.4f,%.4f)|%.3f up=(%.4f,%.4f,%.4f)|%.3f "
                             "pos=(%.1f,%.1f,%.1f)|%.0f view=(%.4f,%.4f) valid=%d\n",
                             s_n, static_cast<unsigned long long>(g_ps2PresentedFrameCounter.load()), state.front[0],
                             state.front[1], state.front[2], len3(state.front), state.up[0], state.up[1], state.up[2],
                             len3(state.up), state.pos[0], state.pos[1], state.pos[2], len3(state.pos), state.viewX, state.viewY,
                             state.valid ? 1 : 0);
            }
            ++s_n;
            if (s_file && (s_n % 30) == 0)
                std::fflush(s_file);
        }
    }

    void vcsSetViewWindow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t camera = getRegU32(ctx, 4), viewWindow = getRegU32(ctx, 5);
        if (viewWindow >= 0x00100000u && viewWindow + 8u <= PS2_RAM_SIZE)
        {
            float vw[2];
            std::memcpy(vw, rdram + viewWindow, sizeof(vw));
            g_vcsFov.camera = camera;
            g_vcsFov.gameX = vw[0];
            g_vcsFov.gameY = vw[1];
            // Remember the window; the camera itself is published once per
            // presented frame from the present path (publishCameraFrame), so
            // publishing here too would just duplicate samples and race the
            // present thread.
            g_vcsViewWindowX = vw[0];
            g_vcsViewWindowY = vw[1];
            const float setting = vcsFovSetting(rdram);
            g_vcsFov.appliedFov = setting;
            if (setting != 70.0f && vw[0] > 0.0f && std::isfinite(vw[0]) && std::isfinite(vw[1]))
            {
                constexpr float kMaxHalfFov = 1.48f; // ~170 degrees
                const float half = std::min(std::atan(vw[0]) * (setting / 70.0f), kMaxHalfFov);
                const float x = std::tan(half);
                vw[1] *= x / vw[0];
                vw[0] = x;
                std::memcpy(rdram + viewWindow, vw, sizeof(vw));
            }
        }
        g_vcsOrigSetViewWindow(rdram, ctx, runtime);
    }

    // CSimpleModelInfo: up to three atomics, most detailed first, each with a
    // draw distance. flags & 3 is the index of the first damaged atomic (0:
    // none), flags & 8 asks for the damaged ones.
    struct StoriesModelLayout
    {
        uint32_t atomics, distances, count, alpha, flags, multiplier;
    };
    constexpr StoriesModelLayout kLcsModelLayout{0x24u, 0x28u, 0x34u, 0x35u, 0x36u, 0x0043BD60u};
    constexpr StoriesModelLayout kVcsModelLayout{0x28u, 0x2Cu, 0x38u, 0x39u, 0x3Au, 0x006F4CACu};

    // A model that has just been loaded fades in over 16 frames (its alpha goes
    // up by 16 each time it is found visible, right after these selectors ran).
    // "Ultra" shows it at once.
    void storiesNoFadeIn(uint8_t *rdram, uint32_t info, const StoriesModelLayout &layout)
    {
        if (ps2HostSettings().noPopIn && info >= 0x00100000u && info <= PS2_RAM_SIZE - 0x40u)
            rdram[info + layout.alpha] = 0xFFu;
    }

    // ---- Widescreen shows more at the sides (both games) ---------------------
    // The games' own widescreen keeps the 4:3 width of view and cuts the top and
    // bottom off (view window tan(FOV/2) by tan(FOV/2) / 1.7778). Here the frame's
    // FOV is widened instead, so the height is the 4:3 one and the sides are new:
    //   tan(wide / 2) = tan(FOV / 2) * (16/9) / (4/3).
    // It is applied where CCamera::Process hands the active camera's FOV to
    // CDraw::SetFOV, which everything about the picture reads: the view window,
    // the culling frustum, the sprites. The camera's own FOV (+0xE8) is not
    // touched, so nothing compounds and the camera logic sees the usual value.
    // Two things followed the FOV and are put back to their 4:3 behaviour:
    //  - the LOD multiplier (70 / FOV): models would switch sooner;
    //  - CSprite::CalcScreenCoors' sizes (screen width and height * 70 / FOV).
    // The particles' own projection and the on-foot aim angles divide or
    // multiply by the aspect as if the width grew, so they are right with this
    // and were not with the cropped view. Cutscenes keep the games' framing.
    // PS2X_WIDE_VIEW=0 keeps the games' cropped view, for comparison.
    constexpr float kWideAspectRatio = (16.0f / 9.0f) / (4.0f / 3.0f);

    struct WideView
    {
        float fovRatio = 1.0f; // the frame's FOV / the camera's; 1: not widened
        float lodWritten = 0.0f;
        PS2Runtime::RecompiledFunction setFov = nullptr, spriteCoors = nullptr;
    } g_wideView;

    // CDraw::SetFOV(fov); only the camera's call is widened (the other two are
    // start-up defaults).
    template<uint32_t CameraReturn, uint32_t CutsceneFlag>
    void wideSetFov(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool s_off = []()
        {
            const char *env = std::getenv("PS2X_WIDE_VIEW");
            return env != nullptr && std::atoi(env) == 0;
        }();
        const float fov = ctx->f[12];
        float ratio = 1.0f;
        if (!s_off && getRegU32(ctx, 31) == CameraReturn && ps2HostSettings().aspect == PS2HostSettings::Aspect::Widescreen &&
            std::isfinite(fov) && fov > 1.0f && fov < 150.0f && vcsRead32(rdram, CutsceneFlag) == 0u)
        {
            constexpr float kHalfDegree = 3.14159265f / 360.0f;
            const float wide = std::atan(std::tan(fov * kHalfDegree) * kWideAspectRatio) / kHalfDegree;
            ratio = wide / fov;
            ctx->f[12] = wide;
        }
        g_wideView.fovRatio = ratio;
        g_wideView.setFov(rdram, ctx, runtime);
    }

    // CSprite::CalcScreenCoors(in, out, &width, &height).
    void wideSpriteCoors(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t width = getRegU32(ctx, 6) & PS2_RAM_MASK, height = getRegU32(ctx, 7) & PS2_RAM_MASK;
        const uint32_t returnPc = getRegU32(ctx, 31);
        g_wideView.spriteCoors(rdram, ctx, runtime);
        const float ratio = g_wideView.fovRatio;
        if (ratio == 1.0f || ctx->pc != returnPc || getRegU32(ctx, 2) == 0u || width + 4u > PS2_RAM_SIZE ||
            height + 4u > PS2_RAM_SIZE)
            return;
        float size[2];
        std::memcpy(&size[0], rdram + width, 4);
        std::memcpy(&size[1], rdram + height, 4);
        size[0] *= ratio / kWideAspectRatio;
        size[1] *= ratio;
        std::memcpy(rdram + width, &size[0], 4);
        std::memcpy(rdram + height, &size[1], 4);
    }

    // Once a frame, after CCamera::Process wrote the multiplier (2 is its cap).
    // The value written here is remembered, so a second call leaves it alone.
    float wideKeepLod(float lod)
    {
        if (g_wideView.fovRatio == 1.0f || lod == g_wideView.lodWritten || !std::isfinite(lod) || lod <= 0.0f || lod > 100.0f)
            return lod;
        return std::max(lod, std::min(lod * g_wideView.fovRatio, 2.0f));
    }

    // ---- How far things are drawn and spawned (both games) -------------------
    // Settings > View. "Ultra" is every distance at its most.
    float storiesDrawDistance()
    {
        return ps2HostSettings().noPopIn ? 6.0f : std::clamp(ps2HostSettings().drawDistance, 0.5f, 6.0f);
    }

    // The haze (see gs_fog.h). The games set the scene camera's far clip once a
    // frame, and we lengthen it there; indoors they first set a short one of
    // their own (1000) for the camera's work and draw with that. So the haze is
    // worked out where the fog's start and end go to the vertices: only an end
    // that we lengthened is moved back, to between the two distances, where the
    // setting says (in proportion: half way is about 2.4 times the original
    // distance at 6x).
    float g_storiesGameFar = 0.0f, g_storiesAppliedFar = 0.0f; // the scene camera's far clip: the game's, and ours

    PS2Runtime::RecompiledFunction g_storiesOrigSetFog = nullptr;

    void storiesSetFog(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const float start = ctx->f[12], applied = ctx->f[13];
        const float far = applied == g_storiesAppliedFar ? g_storiesGameFar : applied;
        float scale = 1.0f, bias = 0.0f;
        if (std::isfinite(start) && std::isfinite(applied) && far > 0.0f && applied > far)
        {
            const float end = std::max(far * std::pow(applied / far, 1.0f - std::clamp(ps2HostSettings().haze, 0.0f, 1.0f)), start + 1.0f);
            if (end < applied)
            {
                scale = (applied - start) / (end - start);
                bias = (end - applied) / (end - start);
            }
        }
        // PS2X_HAZE_LOG: the distances, when they change noticeably.
        if (static const bool s_log = std::getenv("PS2X_HAZE_LOG") != nullptr; s_log)
        {
            static float s_start = -1.0e9f, s_applied = 0.0f;
            if (std::fabs(start - s_start) > 5.0f || std::fabs(applied - s_applied) > 5.0f)
            {
                s_start = start;
                s_applied = applied;
                std::cerr << "[haze] fog from " << start << ", far " << far << " -> " << applied << ": scale " << scale << " bias " << bias
                          << std::endl;
            }
        }
        g_gsFogBias.store(bias, std::memory_order_relaxed);
        g_gsFogScale.store(scale, std::memory_order_relaxed);
        g_storiesOrigSetFog(rdram, ctx, runtime);
    }

    float storiesTrafficDistance()
    {
        // "Ultra" takes at least 2: cars then appear 220-280 units away, a few
        // pixels high. At 3 the games' limits leave the streets nearby rather empty.
        return std::clamp(ps2HostSettings().trafficDistance, ps2HostSettings().noPopIn ? 2.0f : 1.0f, 3.0f);
    }

    // The slider scales every model's own draw distance (the LOD multiplier),
    // but the renderer has two fixed limits:
    //  - ScanWorld looks for ordinary objects in the sectors within 300 units of
    //    the camera. It builds the view's corner points, scaled to 300, and
    //    transforms them; points 5 and 6 are that limit, moved out here before
    //    the transform.
    //  - SetupEntityVisibility: when 330 < distance < the model's largest LOD
    //    distance, distance = that LOD distance, which is fully faded out. The
    //    first of its two GetLargestLodDistance calls is that test: 0 skips it.
    // ScanWorld's lists hold 2000 objects each and are not bounds checked.
    struct StoriesRange
    {
        uint32_t transformReturn = 0, limitTestReturn = 0;
        uint32_t listCounts[3] = {}; // of 2000 each
        PS2Runtime::RecompiledFunction origTransformPoints = nullptr, origLargestLod = nullptr, origEntityVisibility = nullptr;
    } g_range;

    // PS2X_LCS_DRAW_RANGE=<n>: the range multiplier for testing (1: the games' own limits).
    float storiesDrawRange()
    {
        static const char *const s_env = std::getenv("PS2X_LCS_DRAW_RANGE");
        static const float s_forced = s_env != nullptr ? std::strtof(s_env, nullptr) : 0.0f;
        if (s_forced > 0.0f)
            return std::clamp(s_forced, 1.0f, 6.0f);
        // Up to 900 units with the slider at 3x or more; past that it is mostly
        // buildings a few pixels high, at a high cost in geometry.
        return ps2HostSettings().noPopIn ? 6.0f : std::clamp(storiesDrawDistance(), 1.0f, 3.0f);
    }

    void rangeTransformPoints(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 31) == g_range.transformReturn)
        {
            const uint32_t points = getRegU32(ctx, 5) & PS2_RAM_MASK;
            const float range = storiesDrawRange();
            if (range > 1.0f && points + 0x90u <= PS2_RAM_SIZE)
                for (const uint32_t point : {0x50u, 0x60u})
                {
                    float v[3];
                    std::memcpy(v, rdram + points + point, sizeof(v));
                    for (float &c : v)
                        c *= range;
                    std::memcpy(rdram + points + point, v, sizeof(v));
                }
        }
        g_range.origTransformPoints(rdram, ctx, runtime);
    }

    // A leaf without a loop: it always finishes.
    void rangeLargestLod(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool limitTest = getRegU32(ctx, 31) == g_range.limitTestReturn && storiesDrawRange() > 1.0f;
        g_range.origLargestLod(rdram, ctx, runtime);
        if (limitTest)
            ctx->f[0] = 0.0f;
    }

    // At SetupEntityVisibility's entry: no room left in a list, so the object
    // is answered "not visible".
    bool rangeListsFull(const uint8_t *rdram, R5900Context *ctx)
    {
        uint32_t most = 0;
        for (const uint32_t address : g_range.listCounts)
            if (address != 0u)
                most = std::max(most, vcsRead32(rdram, address));
        if (most < 1990u)
            return false;
        setReturnU32(ctx, 0u);
        ctx->pc = getRegU32(ctx, 31);
        return true;
    }

    void rangeEntityVisibility(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!rangeListsFull(rdram, ctx))
            g_range.origEntityVisibility(rdram, ctx, runtime);
    }

    void rangeInstall(PS2Runtime &runtime, const StoriesRange &addresses, uint32_t transformPoints, uint32_t largestLod,
                      uint32_t entityVisibility, PS2Runtime::RecompiledFunction visibilityHook)
    {
        g_range = addresses;
        if ((g_range.origTransformPoints = runtime.lookupFunction(transformPoints)))
            runtime.replaceFunction(transformPoints, &rangeTransformPoints);
        if ((g_range.origLargestLod = runtime.lookupFunction(largestLod)))
            runtime.replaceFunction(largestLod, &rangeLargestLod);
        if ((g_range.origEntityVisibility = runtime.lookupFunction(entityVisibility)))
            runtime.replaceFunction(entityVisibility, visibilityHook);
    }

    // Cars and pedestrians. TheCamera's generation multiplier (70 / FOV, next to
    // the LOD multiplier) scales how far ahead they are created (cars 110-140
    // units, pedestrians 35-60), where they are removed, and how far they are
    // drawn. Written by CCamera::Process every frame; scaled once after that. The
    // wide view (above) must not shorten it.
    // KeepPedestriansLonger (below) leaves its longer value while the function it
    // is for has been stopped at a checkpoint; whoever is next puts this back.
    struct
    {
        float longer = 0.0f, full = 0.0f; // longer is 0: nothing pending
    } g_generationPending;

    void storiesGenerationSettle(uint8_t *rdram, uint32_t address)
    {
        if (g_generationPending.longer == 0.0f)
            return;
        float value = 0.0f;
        std::memcpy(&value, rdram + address, sizeof(value));
        if (value == g_generationPending.longer) // else the camera has written it since
            std::memcpy(rdram + address, &g_generationPending.full, sizeof(float));
        g_generationPending.longer = 0.0f;
    }

    void storiesScaleGeneration(uint8_t *rdram, uint32_t address)
    {
        storiesGenerationSettle(rdram, address);
        static float s_written = 0.0f;
        float value = 0.0f;
        std::memcpy(&value, rdram + address, sizeof(value));
        const float scaled = value * g_wideView.fovRatio * storiesTrafficDistance();
        if (value == s_written || scaled == value || !std::isfinite(value) || value <= 0.0f || value > 100.0f)
            return;
        s_written = scaled;
        std::memcpy(rdram + address, &scaled, sizeof(scaled));
    }

    // Spread over more road, the same number of cars and pedestrians would look
    // sparse: the spawners (GenerateOneRandomCar, AddToPopulation) see a higher
    // density and limit, within the pools (cars 70 / 40, pedestrians 70). They
    // read both at their start; the values are put back after.
    struct StoriesSpawner
    {
        uint32_t density;   // float multiplier, set by scripts
        uint32_t limits[2]; // how many may exist
        uint32_t most;      // below the pool's size, with room for missions
        uint32_t attempts;  // a call, when there should be more than usual
        uint32_t generation; // TheCamera's generation multiplier
        // The function that looks for a place: where the spawner calls it, and
        // the argument register with the address the place is written to.
        uint32_t search, searchReturn, placeRegister;
        uint32_t camera, forward; // TheCamera (position at +0x30) and its view direction (x, y)
        uint32_t pedPool, pedSize; // pedestrians only: pointer to their pool, bytes of one
        uint32_t pools[2];         // pointers to the pools of cars and of pedestrians (also drivers)
        // Cars only, for the pool of pedestrians: bytes of one, where it keeps
        // that it sits in a vehicle, and who made it (2: a script).
        uint32_t person = 0u, seat = 0u, maker = 0u;
    };
    constexpr StoriesSpawner kLcsCars{0x003D56A0u, {0x003D56E0u, 0u}, 50u, 6u, 0x0043BD64u,
                                      0x00148670u, 0x00212FE8u, 6u, 0x0043BBF0u, 0x0043BD44u, 0u, 0u, {0x003D5AECu, 0x003D5AE8u}, 0xCD0u, 0x538u, 0x1ACu};
    constexpr StoriesSpawner kLcsPeds{0x003D7CDCu, {0x003D7CE8u, 0x003D7CECu}, 55u, 3u, 0x0043BD64u,
                                      0x00148C60u, 0x002EDE64u, 5u, 0x0043BBF0u, 0x0043BD44u, 0x003D5AE8u, 0xCD0u, {0u, 0x003D5AE8u}};
    constexpr StoriesSpawner kVcsCars{0x0048A968u, {0x0048A9A8u, 0u}, 30u, 3u, 0x006F4CA0u,
                                      0x00267928u, 0x004308E0u, 6u, 0x006F44D0u, 0x006F4534u, 0u, 0u, {0x00487A98u, 0x00487A94u}, 0xD20u, 0x480u, 0x8F4u};
    constexpr StoriesSpawner kVcsPeds{0x00487FF8u, {0x00488004u, 0x00488008u}, 55u, 3u, 0x006F4CA0u,
                                      0x00268048u, 0x002B1E3Cu, 7u, 0x006F44D0u, 0x006F4534u, 0x00487A94u, 0xD20u, {0u, 0x00487A94u}};

    // Free entries of a pool (cars or pedestrians); `pointer` holds its address.
    uint32_t storiesPoolFree(const uint8_t *rdram, uint32_t pointer)
    {
        const uint32_t pool = vcsRead32(rdram, pointer) & PS2_RAM_MASK;
        if (pool == 0u || pool + 12u > PS2_RAM_SIZE)
            return 0u;
        const uint32_t flags = vcsRead32(rdram, pool + 4u) & PS2_RAM_MASK, count = vcsRead32(rdram, pool + 8u);
        if (count > 256u || flags + count > PS2_RAM_SIZE)
            return 0u;
        uint32_t free = 0;
        for (uint32_t i = 0; i < count; ++i)
            free += (rdram[flags + i] & 0x80u) != 0u ? 1u : 0u;
        return free;
    }

    // Whether more drivers would leave too few entries that a mission can have:
    // the free ones, and those of passers-by, who can be removed (ScriptRoom).
    // People in vehicles and a script's own cannot.
    bool storiesTooManySeated(const uint8_t *rdram, uint32_t pointer, uint32_t person, uint32_t seat, uint32_t maker)
    {
        constexpr uint32_t kForScripts = 20u;
        const uint32_t pool = vcsRead32(rdram, pointer) & PS2_RAM_MASK;
        if (pool == 0u || pool + 12u > PS2_RAM_SIZE)
            return false;
        const uint32_t entries = vcsRead32(rdram, pool) & PS2_RAM_MASK, flags = vcsRead32(rdram, pool + 4u) & PS2_RAM_MASK;
        const uint32_t count = vcsRead32(rdram, pool + 8u);
        if (count > 256u || flags + count > PS2_RAM_SIZE || entries + count * person > PS2_RAM_SIZE)
            return false;
        uint32_t stay = 0;
        for (uint32_t i = 0; i < count; ++i)
            stay += (rdram[flags + i] & 0x80u) == 0u &&
                            (vcsRead32(rdram, entries + i * person + seat) != 0u || rdram[entries + i * person + maker] == 2u)
                        ? 1u
                        : 0u;
        return stay + kForScripts > count;
    }

    // With fewer than 8 free entries in a pool the games delete the car or the
    // pedestrian that is nearest to the camera, one every 8 frames. With the
    // usual traffic that is rare; with more of it, cars vanished as one drove up
    // to them. The spawners below leave more entries free than that, and when a
    // pool gets full all the same, something out of view goes: the function asks
    // of each candidate whether it may be deleted (Test, returning to TestReturn;
    // Refuse is its answer for "no"), and those in view or close by may not.
    template<uint32_t Test, uint32_t TestReturn, uint32_t Refuse, uint32_t Pool, uint32_t Camera, uint32_t Forward>
    struct KeepNearest
    {
        static inline PS2Runtime::RecompiledFunction original = nullptr;
        static void run(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t entity = getRegU32(ctx, 4) & PS2_RAM_MASK;
            if (getRegU32(ctx, 31) == TestReturn && storiesTrafficDistance() > 1.0f && entity + 0x40u <= PS2_RAM_SIZE)
            {
                float at[2], eye[2], forward[2];
                std::memcpy(at, rdram + entity + 0x30u, sizeof(at));
                std::memcpy(eye, rdram + Camera + 0x30u, sizeof(eye));
                std::memcpy(forward, rdram + Forward, sizeof(forward));
                const float dx = at[0] - eye[0], dy = at[1] - eye[1], distance = std::hypot(dx, dy);
                const bool inView = dx * forward[0] + dy * forward[1] > 0.4f * distance * std::hypot(forward[0], forward[1]);
                // The last entries are for whatever the scripts create next.
                const uint32_t free = storiesPoolFree(rdram, Pool);
                const float nearest = inView ? (free < 3u ? 100.0f : 200.0f) : free < 5u ? 20.0f : 45.0f;
                if (free > 0u && distance < nearest)
                {
                    setReturnU32(ctx, Refuse);
                    ctx->pc = TestReturn;
                    return;
                }
            }
            original(rdram, ctx, runtime);
        }
        static void install(PS2Runtime &runtime)
        {
            if ((original = runtime.lookupFunction(Test)))
                runtime.replaceFunction(Test, &run);
        }
    };

    // The games' pools look for a free entry from the one used last (+0xC), once
    // round. A search that finds none stops with that index at the size (+8), and
    // the next one starts behind it: it never meets the end again and takes
    // whatever memory looks like a free entry. Pedestrians were made on top of
    // the vehicles that way. Both games have the fault in every pool; it needs a
    // full one. Here the next search starts at the first entry instead.
    template<uint32_t... Searches>
    struct PoolSearchInside
    {
        template<uint32_t Search>
        struct One
        {
            static inline PS2Runtime::RecompiledFunction original = nullptr;
            static void run(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t pool = getRegU32(ctx, 4) & PS2_RAM_MASK;
                if (pool + 16u <= PS2_RAM_SIZE)
                {
                    const int32_t size = static_cast<int32_t>(vcsRead32(rdram, pool + 8u));
                    if (size > 0 && static_cast<int32_t>(vcsRead32(rdram, pool + 12u)) >= size) // -1: not used yet
                    {
                        const int32_t end = size - 1;
                        std::memcpy(rdram + pool + 12u, &end, sizeof(end));
                    }
                }
                original(rdram, ctx, runtime);
            }
            static void install(PS2Runtime &runtime)
            {
                if ((original = runtime.lookupFunction(Search)))
                    runtime.replaceFunction(Search, &run);
            }
        };
        static void install(PS2Runtime &runtime)
        {
            (One<Searches>::install(runtime), ...);
        }
    };

    // A mission may make a dozen people at once ("Bone Voyeur!" when Toni gets
    // into the van). The games have no answer to a full pool: the script command
    // goes on with no pedestrian and writes to address 0. With our longer
    // distances the pools are much fuller than the missions were made for. So
    // when a script asks for a pedestrian or a vehicle and few entries are left,
    // the games' own function that makes room runs first, whatever the frame (it
    // has its turn every 8th). It only takes passers-by and traffic.
    struct ScriptRoom
    {
        uint32_t create;              // operator new of the kind, or the function a script command makes one with
        uint32_t pool;                // pointer to its pool
        uint32_t remove, frame, turn; // the function that makes room, the frame counter, its turn of 8
        std::array<std::pair<uint32_t, uint32_t>, 4> scripts; // the script commands that create one: return addresses
    };
    constexpr ScriptRoom kLcsPedRoom{0x001D2DD0u, 0x003D5AE8u, 0x002ECF18u, 0x003D9B6Cu, 4u,
                                     {{{0x0010DA48u, 0x0010FF2Cu}, {0x0010FF30u, 0x00111EBCu}, {0x0020A4A0u, 0x0020C594u}, {0x00225570u, 0x00228614u}}}};
    constexpr ScriptRoom kLcsSeatRoom{0x002EF4D0u, 0x003D5AE8u, 0x002ECF18u, 0x003D9B6Cu, 4u,
                                      {{{0x00189428u, 0x00189434u}, {0x00189648u, 0x00189654u}, {}, {}}}};
    constexpr ScriptRoom kLcsCarRoom{0x00327978u, 0x003D5AECu, 0x002156B0u, 0x003D9B6Cu, 2u,
                                     {{{0x0010DA48u, 0x0010FF2Cu}, {0x00228618u, 0x0022ACF4u}, {0x002251D8u, 0x0022540Cu}, {}}}};
    constexpr ScriptRoom kVcsPedRoom{0x001EEC40u, 0x00487A94u, 0x002B0C00u, 0x004CD124u, 4u,
                                     {{{0x004120D8u, 0x0041253Cu}, {0x004137E8u, 0x00413CCCu}, {0x00414820u, 0x00414CE4u}, {0x00417130u, 0x004175E4u}}}};
    constexpr ScriptRoom kVcsSeatRoom{0x002B3CA0u, 0x00487A94u, 0x002B0C00u, 0x004CD124u, 4u,
                                      {{{0x0041A7C8u, 0x0041A7D4u}, {0x0041AA08u, 0x0041AA14u}, {}, {}}}};
    constexpr ScriptRoom kVcsCarRoom{0x003E68E0u, 0x00487A98u, 0x00433188u, 0x004CD124u, 2u,
                                     {{{0x003D03B0u, 0x003D085Cu}, {0x003D40D8u, 0x003D4684u}, {0x00274740u, 0x002749B8u}, {}}}};

    // Runs a game function without arguments to its end; the context is kept. A
    // function that calls itself (deleting a model's frames does) is compiled as
    // a jump, so it returns with `pc` in its own middle and leaves the rest to
    // whoever runs the thread: here, this loop. Returns whether it finished.
    bool storiesRunWhole(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t function, uint32_t sp)
    {
        const R5900Context saved = *ctx;
        const uint32_t back = getRegU32(ctx, 31);
        SET_GPR_U32(ctx, 29, sp);
        ctx->pc = function;
        struct Whole // no checkpoint cuts it short; ended however this is left
        {
            EeScheduler &scheduler;
            explicit Whole(EeScheduler &s) : scheduler(s) { scheduler.beginHostCall(); }
            ~Whole() { scheduler.endHostCall(); }
        };
        bool done = false;
        {
            const Whole whole(runtime->eeScheduler());
            for (int i = 0; i < 100000 && !done && runtime->hasFunction(ctx->pc); ++i)
            {
                // (It may come back to the same place many times: parts side by side.)
                runtime->lookupFunction(ctx->pc)(rdram, ctx, runtime);
                done = ctx->pc == back && getRegU32(ctx, 29) == sp;
            }
        }
        if (!done)
            std::cerr << "[room] 0x" << std::hex << function << " stopped at 0x" << ctx->pc << std::dec << std::endl;
        *ctx = saved;
        return done;
    }

    template<const ScriptRoom &Room>
    struct ScriptRoomHook
    {
        static inline PS2Runtime::RecompiledFunction original = nullptr;
        static void run(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t from = getRegU32(ctx, 31);
            bool script = false;
            for (const auto &[first, last] : Room.scripts)
                script = script || (from > first && from < last);
            // PS2X_SCRIPT_ROOM=<entries> (research): another number; 0 never makes room.
            static const char *const s_test = std::getenv("PS2X_SCRIPT_ROOM");
            const uint32_t enough = s_test != nullptr ? static_cast<uint32_t>(std::strtoul(s_test, nullptr, 10))
                                    : storiesTrafficDistance() > 1.0f ? 6u
                                                                      : 1u; // the original's distances: only when there is none
            if (const uint32_t before = script ? storiesPoolFree(rdram, Room.pool) : enough; before < enough)
            {
                const uint32_t frame = vcsRead32(rdram, Room.frame), turn = (frame & ~7u) | Room.turn;
                std::memcpy(rdram + Room.frame, &turn, sizeof(turn));
                storiesRunWhole(rdram, ctx, runtime, Room.remove, (getRegU32(ctx, 29) - 0x400u) & PS2_RAM_MASK & ~0xFu);
                std::memcpy(rdram + Room.frame, &frame, sizeof(frame));
                static uint32_t s_reports = 0;
                if (s_reports < 40u)
                {
                    ++s_reports;
                    std::cerr << "[room] a script makes a " << (Room.turn == 4u ? "pedestrian" : "vehicle") << ": " << before << " free, "
                              << storiesPoolFree(rdram, Room.pool) << " after making room" << std::endl;
                }
            }
            original(rdram, ctx, runtime);
        }
        static void install(PS2Runtime &runtime)
        {
            if ((original = runtime.lookupFunction(Room.create)))
                runtime.replaceFunction(Room.create, &run);
        }
    };

    // Whether buildings hide the line a..b (defined with the GPS).
    bool gpsBlocked(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sp, const float a[3], const float b[3],
                    float hit[3]);

    // The camera writes the generation multiplier before traffic and pedestrians
    // are updated, and the far clip hook (above) runs after. So it is scaled at
    // the start of each update too, or what was placed far away is removed as too
    // far: seen as cars and pedestrians that vanish on the way to them.
    //   VCS: 0x433008 removes cars, 0x2AFE80 and 0x2B0070 pedestrians.
    //   LCS: 0x215898 removes a car, 0x212938 creates them, 0x2EC290 does both
    //   for pedestrians.
    template<uint32_t Function, uint32_t Generation>
    struct ScaleGenerationBefore
    {
        static inline PS2Runtime::RecompiledFunction original = nullptr;
        static void run(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            storiesScaleGeneration(rdram, Generation);
            original(rdram, ctx, runtime);
        }
        static void install(PS2Runtime &runtime)
        {
            if ((original = runtime.lookupFunction(Function)))
                runtime.replaceFunction(Function, &run);
        }
    };

    // The games fade out pedestrians in view beyond 51 units times the multiplier,
    // but create them up to 60 away. Close by that hardly shows; twice as far,
    // the people straight ahead keep fading away as one walks up to them. So the
    // function that removes them works with a longer limit.
    template<uint32_t Function, uint32_t Generation>
    struct KeepPedestriansLonger
    {
        static inline PS2Runtime::RecompiledFunction original = nullptr;
        static void run(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            storiesGenerationSettle(rdram, Generation);
            float full = 0.0f;
            std::memcpy(&full, rdram + Generation, sizeof(full));
            if (storiesTrafficDistance() <= 1.0f || !(full > 1.0f) || full > 100.0f)
            {
                original(rdram, ctx, runtime);
                return;
            }
            const float longer = full * 1.5f;
            const uint32_t returnPc = getRegU32(ctx, 31);
            std::memcpy(rdram + Generation, &longer, sizeof(longer));
            g_generationPending = {longer, full};
            original(rdram, ctx, runtime);
            if (ctx->pc == returnPc) // finished, not stopped at a checkpoint
                storiesGenerationSettle(rdram, Generation);
        }
        static void install(PS2Runtime &runtime)
        {
            if ((original = runtime.lookupFunction(Function)))
                runtime.replaceFunction(Function, &run);
        }
    };

    template<const StoriesSpawner &Spawner>
    struct StoriesSpawnHook
    {
        static inline PS2Runtime::RecompiledFunction original = nullptr, originalSearch = nullptr;
        // This attempt is for a nearer place that nobody sees (below).
        static inline bool hiddenOnly = false;

        // With only the far places the streets around the player would empty:
        // cars and pedestrians would have to come all the way. So of three
        // attempts one is for the full distance; one for any distance up to it
        // and one for the usual surroundings, both with the spawner's own rules
        // for that distance, but only for a place that is out of view or behind
        // a building. Only the last kind may use the whole limit.
        static void attempt(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const uint32_t (&limits)[2])
        {
            static uint32_t s_random = 0x9E3779B9u;
            s_random = s_random * 1664525u + 1013904223u;
            const uint32_t kind = (s_random >> 24) % 3u; // 0 full distance, 1 up to it, 2 near
            for (int i = 0; i < 2; ++i)
                if (Spawner.limits[i] != 0u)
                {
                    const uint32_t limit = kind == 2u ? limits[i] : limits[i] * 2u / 3u;
                    std::memcpy(rdram + Spawner.limits[i], &limit, sizeof(limit));
                }
            if (kind == 0u)
            {
                original(rdram, ctx, runtime);
                return;
            }
            float full = 0.0f;
            std::memcpy(&full, rdram + Spawner.generation, sizeof(full));
            const float u = static_cast<float>((s_random >> 8) & 0xFFFFu) / 65536.0f, distance = storiesTrafficDistance();
            // From 0.6 (beyond 60 units, where the spawners' rules for places out
            // of view end) to nearly the full distance.
            const float farthest = kind == 2u ? 1.0f : std::max(distance * 0.85f, 1.0f);
            const float shorter = full / distance * (0.6f + (farthest - 0.6f) * u);
            std::memcpy(rdram + Spawner.generation, &shorter, sizeof(shorter));
            hiddenOnly = true;
            original(rdram, ctx, runtime);
            hiddenOnly = false;
            std::memcpy(rdram + Spawner.generation, &full, sizeof(full));
        }

        // Four or more pedestrians within 12 units: the few places that are out of
        // sight would otherwise be used again and again.
        static bool crowded(const uint8_t *rdram, const float at[3])
        {
            const uint32_t pool = vcsRead32(rdram, Spawner.pedPool) & PS2_RAM_MASK;
            if (pool == 0u || pool + 12u > PS2_RAM_SIZE)
                return false;
            const uint32_t entries = vcsRead32(rdram, pool) & PS2_RAM_MASK, flags = vcsRead32(rdram, pool + 4u) & PS2_RAM_MASK;
            const uint32_t count = vcsRead32(rdram, pool + 8u);
            if (count > 256u || flags + count > PS2_RAM_SIZE || entries + count * Spawner.pedSize > PS2_RAM_SIZE)
                return false;
            int near = 0;
            for (uint32_t i = 0; i < count; ++i)
            {
                if ((rdram[flags + i] & 0x80u) != 0u)
                    continue; // a free entry
                float ped[2];
                std::memcpy(ped, rdram + entries + i * Spawner.pedSize + 0x30u, sizeof(ped));
                near += std::hypot(ped[0] - at[0], ped[1] - at[1]) < 12.0f ? 1 : 0;
            }
            return near >= 4;
        }

        static void search(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t returnPc = getRegU32(ctx, 31), place = getRegU32(ctx, Spawner.placeRegister) & PS2_RAM_MASK;
            originalSearch(rdram, ctx, runtime);
            if (Spawner.pedPool != 0u && storiesTrafficDistance() > 1.0f && returnPc == Spawner.searchReturn &&
                ctx->pc == returnPc && getRegU32(ctx, 2) != 0u && place + 12u <= PS2_RAM_SIZE)
            {
                float at[3];
                std::memcpy(at, rdram + place, sizeof(at));
                if (crowded(rdram, at))
                {
                    setReturnU32(ctx, 0u);
                    return;
                }
            }
            if (!hiddenOnly || returnPc != Spawner.searchReturn || ctx->pc != returnPc || getRegU32(ctx, 2) == 0u ||
                place + 12u > PS2_RAM_SIZE)
                return;
            float at[3], eye[3], forward[2], hit[3];
            std::memcpy(at, rdram + place, sizeof(at));
            std::memcpy(eye, rdram + Spawner.camera + 0x30u, sizeof(eye));
            std::memcpy(forward, rdram + Spawner.forward, sizeof(forward));
            const float dx = at[0] - eye[0], dy = at[1] - eye[1], distance = std::hypot(dx, dy);
            if (distance < 1.0f || dx * forward[0] + dy * forward[1] < 0.4f * distance * std::hypot(forward[0], forward[1]))
                return; // out of view
            const uint32_t sp = (getRegU32(ctx, 29) - 0x400u) & PS2_RAM_MASK & ~0xFu;
            for (const float side : {0.0f, -3.0f, 3.0f})
            {
                const float to[3] = {at[0] - dy / distance * side, at[1] + dx / distance * side, at[2] + 1.6f};
                if (!gpsBlocked(rdram, ctx, runtime, sp, eye, to, hit))
                {
                    setReturnU32(ctx, 0u); // in sight: no place found
                    return;
                }
            }
        }

        static void run(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // The camera may have written it again since it was last scaled.
            storiesScaleGeneration(rdram, Spawner.generation);
            // The area grows with the square of the distance.
            const float more = storiesTrafficDistance() * storiesTrafficDistance();
            if (more == 1.0f)
            {
                original(rdram, ctx, runtime);
                return;
            }
            const uint32_t returnPc = getRegU32(ctx, 31);
            // Leave room in the pools (see KeepNearest).
            const auto room = [&]()
            {
                for (const uint32_t pool : Spawner.pools)
                    if (pool != 0u && storiesPoolFree(rdram, pool) < 10u)
                        return false;
                return Spawner.person == 0u || !storiesTooManySeated(rdram, Spawner.pools[1], Spawner.person, Spawner.seat, Spawner.maker);
            };
            if (!room())
            {
                setReturnU32(ctx, 0u);
                ctx->pc = returnPc;
                return;
            }
            float density = 0.0f;
            std::memcpy(&density, rdram + Spawner.density, sizeof(density));
            const float denser = density * more;
            std::memcpy(rdram + Spawner.density, &denser, sizeof(denser));
            uint32_t limits[2] = {}, higher[2] = {};
            for (int i = 0; i < 2; ++i)
                if (Spawner.limits[i] != 0u)
                {
                    limits[i] = vcsRead32(rdram, Spawner.limits[i]);
                    higher[i] = std::max(limits[i], std::min(Spawner.most, static_cast<uint32_t>(limits[i] * more)));
                }
            // Places far away fail more often (no road there, too close to
            // another car), so there are more attempts. One that was
            // stopped at a checkpoint is left to finish on its own.
            const R5900Context entry = *ctx;
            attempt(rdram, ctx, runtime, higher);
            for (uint32_t i = 1; i < Spawner.attempts && ctx->pc == returnPc && room(); ++i)
            {
                *ctx = entry;
                attempt(rdram, ctx, runtime, higher);
            }
            std::memcpy(rdram + Spawner.density, &density, sizeof(density));
            for (int i = 0; i < 2; ++i)
                if (Spawner.limits[i] != 0u)
                    std::memcpy(rdram + Spawner.limits[i], &limits[i], sizeof(limits[i]));
        }

        static void install(PS2Runtime &runtime, uint32_t address)
        {
            if ((original = runtime.lookupFunction(address)))
                runtime.replaceFunction(address, &run);
            if ((originalSearch = runtime.lookupFunction(Spawner.search)))
                runtime.replaceFunction(Spawner.search, &search);
        }
    };

    // Draw distance (far part): RwCameraSetFarClipPlane(camera, far)
    // (0x18F400, far at camera + 0x7C) on the main camera gets the game's
    // value times the setting; kept for re-applying, like the FOV.
    PS2Runtime::RecompiledFunction g_vcsOrigSetFarClip = nullptr;
    float g_vcsGameFarClip = 0.0f, g_vcsAppliedDrawDistance = 1.0f;

    float vcsDrawDistanceSetting()
    {
        return storiesDrawDistance();
    }

    // The hidden mission challenges, followed once per game frame.
    stories::ChallengeTracker g_vcsChallenges{stories::kVcsChallenges}, g_lcsChallenges{stories::kLcsChallenges};

    void vcsMissionRetryFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // below (shared retry)
    void vcsAutosaveTail(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    void vcsInstallAutosave(PS2Runtime &runtime);

    void vcsSetFarClip(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        {
            // Once per frame (this hook can run more often): mission retry.
            static uint64_t s_lastTick = ~0ull;
            const uint64_t tick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
            if (tick != s_lastTick)
            {
                s_lastTick = tick;
                vcsMissionRetryFrame(rdram, ctx, runtime);
                g_vcsChallenges.frame(rdram, ps2AchievementsCheating());
            }
        }
        const uint32_t camera = getRegU32(ctx, 4);
        if (camera != 0u && camera == g_vcsFov.camera && std::isfinite(ctx->f[12]) && ctx->f[12] > 0.0f)
        {
            {
                // TheCamera's LOD multiplier (0x6F44D0 + 0x7DC).
                float lod = 0.0f;
                std::memcpy(&lod, rdram + kVcsModelLayout.multiplier, sizeof(lod));
                if (const float kept = wideKeepLod(lod); kept != lod)
                {
                    g_wideView.lodWritten = kept;
                    std::memcpy(rdram + kVcsModelLayout.multiplier, &kept, sizeof(kept));
                }
            }
            storiesScaleGeneration(rdram, 0x006F4CA0u);
            g_vcsGameFarClip = ctx->f[12];
            g_vcsAppliedDrawDistance = vcsDrawDistanceSetting();
            ctx->f[12] = g_vcsGameFarClip * g_vcsAppliedDrawDistance;
            g_storiesGameFar = g_vcsGameFarClip;
            g_storiesAppliedFar = ctx->f[12];
        }
        g_vcsOrigSetFarClip(rdram, ctx, runtime);
        vcsAutosaveTail(rdram, ctx, runtime);
    }

    // Draw distance (detail part): CCam::Process (0x294540) ends with the
    // LOD distance multiplier, tan(35 deg) / tan(FOV / 2), at CCam + 0x138;
    // for TheCamera.Cams[0] (0x6F4540, the one in use) that is 0x6F4678,
    // read by the renderer after CCamera::Process. Only a freshly computed
    // value is scaled (an unchanged one was ours: it must not compound).
    float g_vcsLodWritten = 0.0f;

    void vcsScaleLodDistance(uint8_t *rdram)
    {
        constexpr uint32_t kLodMultiplier = 0x006F4678u;
        float value = 0.0f;
        std::memcpy(&value, rdram + kLodMultiplier, sizeof(value));
        if (value == g_vcsLodWritten || !std::isfinite(value) || value <= 0.0f || value > 100.0f)
            return;
        value *= vcsDrawDistanceSetting();
        std::memcpy(rdram + kLodMultiplier, &value, sizeof(value));
        g_vcsLodWritten = value;
    }

    // "Prefer high-detail models": the two selectors, GetAtomicFromDistance and
    // GetLastAtomic (Last), with the game's own visible / not visible decision,
    // but answering with the most detailed loaded atomic of the same group.
    //
    // Both selectors are decided here in one step rather than by running the
    // original and replacing its result: a recompiled function can return at
    // a loop's checkpoint before it is finished, with $v0 still its loop index
    // and pc not at $ra. Replacing $v0 then made the game read an atomic from
    // atomics[our pointer], take that garbage's "geometry" and count references
    // in it, which wrote to random memory (the picture freezes of 2026-12).
    template<bool Last>
    bool storiesDetailedAtomic(const uint8_t *rdram, R5900Context *ctx, const StoriesModelLayout &layout, float scale)
    {
        const uint32_t info = getRegU32(ctx, 4);
        if (info < 0x00100000u || info > PS2_RAM_SIZE - 0x40u)
            return false;
        uint32_t atomics = 0;
        uint16_t flags = 0;
        std::memcpy(&atomics, rdram + info + layout.atomics, sizeof(atomics));
        std::memcpy(&flags, rdram + info + layout.flags, sizeof(flags));
        const uint32_t count = rdram[info + layout.count], damaged = flags & 3u;
        if (count == 0u || count > 3u || damaged >= count || atomics < 0x00100000u ||
            atomics > PS2_RAM_SIZE - count * sizeof(uint32_t))
            return false; // the original handles it
        const bool wantDamaged = (flags & 8u) != 0u;
        const uint32_t first = wantDamaged ? damaged : 0u;
        const uint32_t end = !wantDamaged && damaged != 0u ? damaged : count;

        float multiplier = 0.0f;
        std::memcpy(&multiplier, rdram + layout.multiplier, sizeof(multiplier));
        const auto inRange = [&](uint32_t index)
        {
            float distance = 0.0f;
            std::memcpy(&distance, rdram + info + layout.distances + index * 4u, sizeof(distance));
            return ctx->f[12] < distance * multiplier * scale;
        };
        const auto atomicAt = [&](uint32_t index)
        {
            uint32_t atomic = 0;
            std::memcpy(&atomic, rdram + atomics + index * 4u, sizeof(atomic));
            return atomic;
        };

        uint32_t selected = 0u;
        if constexpr (Last)
            selected = inRange(end - 1u) ? atomicAt(end - 1u) : 0u;
        else
        {
            uint32_t index = first;
            while (index < count && !inRange(index))
                ++index;
            if (index >= end && index < count)
                return false; // past its own group: leave the game's choice
            selected = index < count ? atomicAt(index) : 0u;
        }
        for (uint32_t index = first; selected != 0u && index < end; ++index)
            if (const uint32_t atomic = atomicAt(index); atomic != 0u)
            {
                selected = atomic;
                break;
            }
        setReturnU32(ctx, selected);
        ctx->pc = getRegU32(ctx, 31);
        return true;
    }

    // The simple-model selectors serve world visibility and the distance-fade
    // path. VCS reads a second camera multiplier at 0x6F4CAC. Its native
    // camera also uses that field, so scale it only inside these leaf calls.
    // (The functions read it before their loop, so one that returns at a
    // checkpoint keeps the scaled value when it resumes.)
    enum class StoriesSelector
    {
        FromDistance,
        Last,
        LargestDistance, // no atomic to choose
    };

    template<uint32_t Address, StoriesSelector Kind>
    struct VcsWorldLod
    {
        static inline PS2Runtime::RecompiledFunction original = nullptr;

        static void run(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            constexpr uint32_t multiplierAddress = kVcsModelLayout.multiplier;
            const float scale = vcsDrawDistanceSetting();
            if constexpr (Kind != StoriesSelector::LargestDistance)
                storiesNoFadeIn(rdram, getRegU32(ctx, 4), kVcsModelLayout);
            if constexpr (Kind != StoriesSelector::LargestDistance)
                if (ps2HostSettings().preferHighDetailModels &&
                    storiesDetailedAtomic<Kind == StoriesSelector::Last>(rdram, ctx, kVcsModelLayout, scale))
                    return;
            if (scale != 1.0f)
            {
                float native = 0.0f;
                std::memcpy(&native, rdram + multiplierAddress, sizeof(native));
                const float scaled = native * scale;
                std::memcpy(rdram + multiplierAddress, &scaled, sizeof(scaled));
                original(rdram, ctx, runtime);
                std::memcpy(rdram + multiplierAddress, &native, sizeof(native));
            }
            else
                original(rdram, ctx, runtime);
        }

        static void install(PS2Runtime &runtime)
        {
            if ((original = runtime.lookupFunction(Address)))
                runtime.replaceFunction(Address, &run);
        }
    };

    // LCS: its multiplier is already scaled (lcsSetFarClip).
    template<uint32_t Address, bool Last>
    struct LcsWorldLod
    {
        static inline PS2Runtime::RecompiledFunction original = nullptr;

        static void run(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            storiesNoFadeIn(rdram, getRegU32(ctx, 4), kLcsModelLayout);
            if (!ps2HostSettings().preferHighDetailModels || !storiesDetailedAtomic<Last>(rdram, ctx, kLcsModelLayout, 1.0f))
                original(rdram, ctx, runtime);
        }

        static void install(PS2Runtime &runtime)
        {
            if ((original = runtime.lookupFunction(Address)))
                runtime.replaceFunction(Address, &run);
        }
    };

    // RwFrameUpdateObjects; CCamera::Process calls it (returning to
    // 0x37AE5C) right after copying TheCamera's matrix into the RenderWare
    // camera's frame, so the look offset reaches rendering only.
    PS2Runtime::RecompiledFunction g_vcsOrigFrameUpdate = nullptr;

    // The radio wheel's station logos, from the game's own GAME.DTZ (names in
    // station order; see ps2_stories_xtx.cpp). Read in the background at
    // every start: it fills the icon cache when incomplete and gives each
    // logo's texture-pack key, so a mod that replaces a logo replaces it on
    // the wheel too.
    void storiesLoadWheelIcons(std::vector<std::string> names, Ps2StoriesLayout layout,
                               const std::filesystem::path &relativeDtz)
    {
        // Each game's own path: VCS PS2/GAME.DTZ, LCS CHK/PS2/GAME.DTZ.
        const std::filesystem::path dtz = PS2Runtime::getIoPaths().cdRoot / relativeDtz;
        const bool cached = ps2RadioWheelIconsCached();
        std::thread([dtz, cached, names = std::move(names), layout]()
                    {
                        const auto start = std::chrono::steady_clock::now();
                        const auto textures = ps2StoriesReadTextures(dtz, names, layout);
                        for (const auto &t : textures)
                        {
                            const int station = static_cast<int>(
                                std::find(names.begin(), names.end(), t.name) - names.begin());
                            ps2RadioWheelSetIconModKey(station, t.clutHash, t.gsBits);
                            if (!cached)
                                ps2RadioWheelSetIcon(station, t.width, t.height, t.rgba.data());
                        }
                        std::cerr << "[radio wheel] " << textures.size() << " of " << names.size()
                                  << " station icons read from " << dtz.string() << " in "
                                  << std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - start)
                                         .count()
                                  << " ms" << std::endl;
                    })
            .detach();
    }

    // ---- Weapon wheel (VCS) ------------------------------------------------
    // The player's weapon slots: 10 at ped +0x578, 0x1C each (type +0, clip
    // +8, total +0xC), the current slot the byte at +0x789; choosing a slot
    // writes the player's selected slot (+0xCC8) and the game switches to it
    // itself, as from its own weapon cycling.
    std::atomic<uint8_t *> g_vcsRdram{nullptr};

    const char *vcsWeaponName(int type)
    {
        // The game's weapon types (its list at 0x3C4548, Unarmed..Binoculars),
        // named as players know them; where the internal name and the HUD
        // icon disagree the icon wins (Tec9 slot: Skorpion, M60: M249).
        static const char *const kNames[] = {
            "Fist", "Brass Knuckles", "Screwdriver", "Golf Club", "Nightstick", "Knife", "Baseball Bat", "Hammer",
            "Meat Cleaver", "Machete", "Katana", "Chainsaw", "Grenades", "Remote Grenades", "Land Mines",
            "Sea Mines", "Tear Gas", "Molotovs", "Rocket", "Pistol", "Python", "Shotgun", "SPAS-12",
            "Stubby Shotgun", "Skorpion", "Uzi", "Silenced Ingram", "MP5", "M4", "AK-47", "Sniper Rifle",
            "Laser Scope Sniper", "Rocket Launcher", "Flamethrower", "M249", "Minigun", "Detonator",
            "Heli Cannon", "Camera", "Binoculars"};
        return (type >= 0 && type < static_cast<int>(sizeof(kNames) / sizeof(kNames[0]))) ? kNames[type] : "";
    }

    bool vcsWeaponShowsAmmo(int type)
    {
        return type >= 12 && type != 36 && type != 39; // thrown and guns (camera: film)
    }

    bool vcsWeaponSlots(Ps2WeaponSlot *slots, int &current)
    {
        const uint8_t *rdram = g_vcsRdram.load(std::memory_order_acquire);
        if (rdram == nullptr)
            return false;
        const uint32_t ped = vcsPlayerPed(rdram);
        if (ped == 0u || ped + 0xD00u > PS2_RAM_SIZE)
            return false;
        auto read32 = [rdram](uint32_t a)
        {
            int32_t v = 0;
            std::memcpy(&v, rdram + a, 4);
            return v;
        };
        for (int k = 0; k < kWeaponWheelSlots; ++k)
        {
            const uint32_t at = ped + 0x578u + static_cast<uint32_t>(k) * 0x1Cu;
            const int type = read32(at);
            slots[k].type = (type > 0 && type < 64) || k == 0 ? std::max(0, type) : -1;
            slots[k].clip = read32(at + 8u);
            slots[k].total = read32(at + 0xCu);
        }
        current = static_cast<int8_t>(rdram[ped + 0x789u]);
        return true;
    }

    // The HUD icon of each weapon type: a texture in that weapon's own
    // dictionary in GTA3PS2.IMG ("" where none is known).
    const char *const kVcsWeaponIcons[] = {
        "fist", "brassknuckle", "butt_knife", "golfclub", "nitestick", "knifecur", "bat", "handaxe", "gaff",
        "machete", "katana", "chnsaw", "grenade", "gren_rem", "landmine", "", "teargas", "molotov", "",
        "beretta", "python", "chromegun", "shotgspa", "buddyshot", "skorpion", "uzi", "ingramsl", "mplng", "m16",
        "ak47", "sniper", "laser", "rocketla", "flame", "m249", "minigun", "bomb", "", "camera", "binoculars"};

    // PS2X_TELEPORT_TEST=<vsync>:<x>,<y>,<z>;... (scripted research, both
    // games): put the player (or their vehicle) there at that vsync (the city loads around them).
    // @<file> reads the list from a file: Windows allows 32767 characters in a
    // variable, a three-minute drive needs more.
    void testTeleport(uint8_t *rdram, PS2Runtime *runtime, uint32_t ped, uint32_t vehicle)
    {
        struct Stop
        {
            unsigned long long tick;
            float position[3];
        };
        static const std::vector<Stop> s_stops = []()
        {
            std::vector<Stop> stops;
            const char *at = std::getenv("PS2X_TELEPORT_TEST");
            std::string text;
            if (at != nullptr && *at == '@')
            {
                std::ifstream file(at + 1);
                text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
                if (text.empty())
                    std::cerr << "[teleport] cannot read " << at + 1 << std::endl;
                at = text.c_str();
            }
            while (at != nullptr && *at != '\0')
            {
                Stop stop{};
                if (std::sscanf(at, "%llu:%f,%f,%f", &stop.tick, &stop.position[0], &stop.position[1], &stop.position[2]) == 4)
                    stops.push_back(stop);
                at = std::strchr(at, ';');
                if (at != nullptr)
                    ++at;
            }
            return stops;
        }();
        static size_t s_next = 0;
        if (s_next >= s_stops.size() || runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed) < s_stops[s_next].tick)
            return;
        const float *position = s_stops[s_next++].position;
        if (ped == 0u)
            return;
        std::memcpy(rdram + (vehicle != 0u ? vehicle : ped) + 0x30u, position, 12);
        std::cerr << "[teleport] " << position[0] << ", " << position[1] << ", " << position[2] << std::endl;
    }

    void vcsFrameUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        testTeleport(rdram, runtime, vcsPlayerPed(rdram), findPlayerVehicle(rdram));
        // PS2X_WEAPON_SLOT_TEST=<vsync>:<slot> (research, weapon wheel): select
        // a weapon slot by the player's "selected slot" byte (+0xCC8); the
        // game's own switch (compared with current, +0x789) does the rest.
        if (static const char *s_slotTest = std::getenv("PS2X_WEAPON_SLOT_TEST"); s_slotTest != nullptr)
        {
            static bool s_done = false;
            const uint64_t tick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
            if (!s_done && tick >= std::strtoull(s_slotTest, nullptr, 10))
                if (const uint32_t ped = vcsPlayerPed(rdram); ped != 0u)
                {
                    s_done = true;
                    const char *colon = std::strchr(s_slotTest, ':');
                    const int slot = colon ? std::atoi(colon + 1) : 0;
                    std::cerr << "[weapon] select slot " << slot << " (current " << int(rdram[ped + 0x789u])
                              << ", selected " << int(rdram[ped + 0xCC8u]) << ")" << std::endl;
                    rdram[ped + 0xCC8u] = static_cast<uint8_t>(slot);
                }
        }
        vcsPedDump(rdram);
        // The game's silent slot is our Custom Soundtracks station: keep its GXT
        // name "Custom" (or "Radio Off" while the radio is switched off).
        vcsKeepCustomName(rdram);
        // Button-name text ("L1", "CROSS", ...) follows the prompt set too.
        vcsApplyButtonText(rdram);
        // The game's widescreen option follows the port's aspect setting.
        vcsApplyWidescreen(rdram);
        // Radio Off re-tune: push the game to its silent slot exactly once, on
        // the first frame after the radio switches off, then leave the station
        // alone - the game's own update then holds the silent slot (no station
        // audio, the engine and atmosphere keep playing), and a later station
        // press is free to move away and switch the radio back on.
        // Radio wheel: Radio Off is the runtime's switch (as the D-pad hold);
        // a station or Custom Soundtracks switches it back on and is applied
        // on one L1 press the pad plays to the game (vcsWheelStationChange).
        // Weapon wheel: the window thread reads the slots from here; a choice
        // becomes the player's selected slot (the game does the switch).
        g_vcsRdram.store(rdram, std::memory_order_release);
        if (const int slot = ps2WeaponWheelTakeChoice(); slot >= 0 && slot < kWeaponWheelSlots)
            if (const uint32_t ped = vcsPlayerPed(rdram); ped != 0u && ped + 0xD00u <= PS2_RAM_SIZE)
                rdram[ped + 0xCC8u] = static_cast<uint8_t>(slot);
        if (const int choice = ps2RadioWheelTakeChoice(); choice >= 0)
        {
            if (choice == kRadioWheelOff)
                ps2MusicStationSetRadioOff(true);
            else
            {
                if (ps2MusicStationRadioOff())
                    ps2MusicStationSetRadioOff(false);
                const int target = choice == kRadioWheelCustom ? 9 : choice;
                if (g_vcsRadioStation.load(std::memory_order_relaxed) != static_cast<uint32_t>(target))
                {
                    g_vcsWheelTarget.store(target, std::memory_order_relaxed);
                    ps2RadioWheelRequestTap();
                }
            }
        }
        radioWheelTimeScale(rdram, 0x004CD168u);
        const uint32_t radioVehicle = findPlayerVehicle(rdram);
        ps2RadioWheelSetAvailable(radioVehicle == 0u || vcsVehicleHasRadio(rdram, radioVehicle));
        // The wheel's press has registered once the pending step (0x48613C,
        // +1 per L1 press) is set: replace it with chosen - current. The game
        // previews (station + step) in its pop-up while it waits to apply
        // (0x189F68) and applies it later (0x18A024 -> 0x18B8D8), so writing
        // it here shows the right name throughout; vcsWheelStationChange is the
        // fallback if the press is applied in the same frame.
        if (const int target = g_vcsWheelTarget.load(std::memory_order_relaxed); target >= 0)
        {
            uint32_t step = 0;
            std::memcpy(&step, rdram + 0x0048613Cu, sizeof(step));
            const uint32_t entity = step != 0u ? vcsRadioEntity(rdram, ctx, runtime) : 0u;
            if (entity >= 0x00100000u && entity + 0x2BAu < PS2_RAM_SIZE && rdram[entity + 0x2BAu] <= 9u)
            {
                const uint32_t want = (static_cast<uint32_t>(target) + 10u - rdram[entity + 0x2BAu]) % 10u;
                std::memcpy(rdram + 0x0048613Cu, &want, sizeof(want)); // 0: stays (already there)
                g_vcsWheelTarget.store(-1, std::memory_order_relaxed);
                if (std::getenv("PS2X_RADIO_TRACE") != nullptr)
                    std::cerr << "[radio] wheel: pending step " << step << " -> " << want << std::endl;
            }
        }
        static bool s_pushedWhileOff = false;
        if (!ps2MusicStationRadioOff())
            s_pushedWhileOff = false;
        else if (!s_pushedWhileOff)
        {
            s_pushedWhileOff = true;
            rdram[0x004E4756u] = 9u;
            rdram[0x004E4755u] = 9u;
            rdram[0x004E475Bu] = 9u;
            const uint32_t entity = vcsRadioEntity(rdram, ctx, runtime);
            if (entity >= 0x00100000u && entity + 0x2BAu < PS2_RAM_SIZE)
                rdram[entity + 0x2BAu] = 9u;
            if (std::getenv("PS2X_RADIO_TRACE") != nullptr)
                std::cerr << "[radio] pushed to silent slot once" << std::endl;
        }
        if (getRegU32(ctx, 31) == 0x0037AE5Cu)
        {
            vcsScaleLodDistance(rdram);
            // A new FOV setting: re-issue the game's last view window.
            const uint32_t camera = g_vcsFov.camera;
            if (g_vcsOrigSetViewWindow && camera >= 0x00100000u && camera + 0x70u <= PS2_RAM_SIZE &&
                g_vcsFov.appliedFov != vcsFovSetting(rdram))
            {
                const R5900Context saved = *ctx;
                const float vw[2] = {g_vcsFov.gameX, g_vcsFov.gameY};
                std::memcpy(rdram + camera + 0x60u, vw, sizeof(vw));
                SET_GPR_U32(ctx, 4, camera);
                SET_GPR_U32(ctx, 5, camera + 0x60u);
                vcsSetViewWindow(rdram, ctx, runtime);
                *ctx = saved;
            }
            if (g_vcsOrigSetFarClip && camera >= 0x00100000u && g_vcsGameFarClip > 0.0f &&
                g_vcsAppliedDrawDistance != vcsDrawDistanceSetting())
            {
                const R5900Context saved = *ctx;
                SET_GPR_U32(ctx, 4, camera);
                ctx->f[12] = g_vcsGameFarClip;
                vcsSetFarClip(rdram, ctx, runtime);
                *ctx = saved;
            }
        }
        g_vcsOrigFrameUpdate(rdram, ctx, runtime);
    }

    // ---------------------------------------------------------------------
    // Weapon-work test aid.
    // PS2X_VCS_LOS_TRACE=1: who calls CWorld::ProcessLineOfSight (0x1908C0), by
    // return address, with a sample of the segment; reported every ~10 s.
    // Over the right shoulder: Source (+0x20, copy +0x50) moved right, up a
    // little and in, Front unchanged - the crosshair at the screen centre
    // then looks past the player. Undone by vcsRestoreCamBackups before the
    // next camera update.
    void vcsFreeAimOffsetCam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam)
    {
        if (cam < 0x00100000u || cam + 0x80u > PS2_RAM_SIZE)
            return;
        VcsFreeAim &aim = g_vcsFreeAim;
        vcsFreeAimUndoOffset(rdram); // never stack two
        float *c = reinterpret_cast<float *>(rdram + cam);
        float *front = c + 0x10 / 4, *source = c + 0x20 / 4, *copy = c + 0x50 / 4, *up = c + 0x60 / 4;
        float right[3] = {front[1] * up[2] - front[2] * up[1], front[2] * up[0] - front[0] * up[2],
                          front[0] * up[1] - front[1] * up[0]};
        const float length = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
        if (!(length > 1e-4f) || !std::isfinite(length))
            return;
        for (float &v : right)
            v /= length;
        float *fields[4] = {front, source, copy, up};
        for (int f = 0; f < 4; ++f)
            std::memcpy(aim.original[f], fields[f], 12);
        const float b = aim.blend;
        // Level the view: the follow camera looks down at the player, which
        // put the screen centre on the ground a few metres ahead. Front and
        // Up turn up about the camera's right axis.
        constexpr float kTiltUp = 0.12f; // ~7 degrees
        // About +right a positive angle takes Front towards Up (right x
        // front = up), i.e. tilts the view up.
        vcsRotate(front, right, b * kTiltUp);
        vcsRotate(up, right, b * kTiltUp);
        // Over the right shoulder, a little lower (nearer head height: with
        // the view levelled the player otherwise sinks to the bottom) and in.
        constexpr float kRight = 0.45f, kUp = -0.25f, kIn = 0.35f;
        float offset[3];
        for (int i = 0; i < 3; ++i)
            offset[i] = b * (kRight * right[i] + kUp * up[i] + kIn * front[i]);
        aimOffsetRoom(rdram, ctx, runtime, &vcsLineOfSightBlocked, vcsPlayerPed(rdram), source, offset, aim.room);
        for (float &v : offset)
            v *= aim.room;
        for (float *v : {source, copy})
            for (int i = 0; i < 3; ++i)
                v[i] += offset[i];
        for (int f = 0; f < 4; ++f)
            std::memcpy(aim.written[f], fields[f], 12);
        aim.offsetCam = cam;
    }

    // The crosshair ray, from the (offset) camera through the screen centre,
    // against buildings, vehicles, peds and objects (not the player).
    void vcsFreeAimMeasure(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam)
    {
        VcsFreeAim &aim = g_vcsFreeAim;
        float source[3], front[3];
        std::memcpy(source, rdram + cam + 0x20u, 12);
        std::memcpy(front, rdram + cam + 0x10u, 12);
        const float length = std::sqrt(front[0] * front[0] + front[1] * front[1] + front[2] * front[2]);
        if (!(length > 1e-4f) || !std::isfinite(length + source[0] + source[1] + source[2]))
            return;
        constexpr float kReach = 150.0f;
        float start[3], far[3], hit[3];
        aimRayStart(rdram, ctx, runtime, &vcsLineOfSightBlocked, vcsPlayerPed(rdram), source, front, length, start);
        for (int i = 0; i < 3; ++i)
            far[i] = start[i] + front[i] / length * kReach;
        const bool blocked = vcsLineOfSightBlocked(rdram, ctx, runtime, start, far, vcsPlayerPed(rdram), hit, true);
        std::memcpy(aim.aimPoint, blocked ? hit : far, sizeof(aim.aimPoint));
        aimPosePoint(rdram, vcsPlayerPed(rdram), source, front, length, aim.aimPoint, aim.posePoint);
        aim.aimValid = true;
        aim.aimFrame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
    }

    // Turns a player instant-hit shot (CWeapon::FireInstantHit 0x2C3E48 calls
    // ProcessLineOfSight through the wrapper 0x2D0870, which returns to
    // 0x2D08B8 and keeps its caller's return address at sp+0x30; the shooter
    // stays in s4) by the rotation that takes the ped's facing to the
    // crosshair point. Writes the end point (a1) in place: the impact and the
    // tracer are both built from it.
    void vcsFreeAimShot(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const VcsFreeAim &aim = g_vcsFreeAim;
        static const bool s_log = std::getenv("PS2X_FREE_AIM_LOG") != nullptr;
        auto skip = [&](const char *why)
        {
            if (s_log)
                std::fprintf(stderr, "[freeaim] f=%llu shot left alone: %s\n",
                             (unsigned long long)g_ps2PresentedFrameCounter.load(std::memory_order_relaxed), why);
        };
        if (!aim.held || !aim.aimValid || !runtime->padBackend().freeAimHeld())
            return skip(!aim.held ? "not aiming" : !aim.aimValid ? "no aim point" : "aim released");
        const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        if (frame > aim.aimFrame + 8u)
            return skip("aim point stale");
        const uint32_t sp = getRegU32(ctx, 29);
        if (sp + 0x34u > PS2_RAM_SIZE)
            return;
        uint32_t outer = 0;
        std::memcpy(&outer, rdram + sp + 0x30u, 4);
        if (outer < 0x002C3E48u || outer >= 0x002C5320u)
            return; // not FireInstantHit
        const uint32_t ped = vcsPlayerPed(rdram);
        if (ped == 0u || getRegU32(ctx, 20) != ped)
            return; // someone else's shot
        const uint32_t p1 = getRegU32(ctx, 4), p2 = getRegU32(ctx, 5);
        if (p1 < 0x1000u || p1 + 12u > PS2_RAM_SIZE || p2 < 0x1000u || p2 + 12u > PS2_RAM_SIZE)
            return;
        float from[3], to[3], facing[3];
        std::memcpy(from, rdram + p1, 12);
        std::memcpy(to, rdram + p2, 12);
        std::memcpy(facing, rdram + ped + 0x10u, 12); // the ped matrix's forward
        // In the aiming pose the shot is made at the invisible target instead.
        if (const uint32_t entity = vcsAimEntity(rdram, ped))
            for (uint32_t i = 0; i < 3u; ++i)
                facing[i] = vcsReadF(rdram, entity + 0x30u + i * 4u) - from[i];
        auto normalize = [](float v[3])
        {
            const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (!(l > 1e-5f) || !std::isfinite(l))
                return false;
            for (int i = 0; i < 3; ++i)
                v[i] /= l;
            return true;
        };
        const float *const at = aimShotPoint(from, facing, aim.aimPoint, aim.posePoint);
        float want[3] = {at[0] - from[0], at[1] - from[1], at[2] - from[2]};
        float shot[3] = {to[0] - from[0], to[1] - from[1], to[2] - from[2]};
        if (!normalize(want) || !normalize(facing))
            return;
        const float c = facing[0] * want[0] + facing[1] * want[1] + facing[2] * want[2];
        if (!(c > 0.0f)) // more than 90 degrees off: the ped has not turned yet
            return skip("more than 90 degrees from the ped's facing");
        // Rodrigues with k = facing x want: v' = v c + k x v + k (k.v) / (1 + c).
        const float k[3] = {facing[1] * want[2] - facing[2] * want[1], facing[2] * want[0] - facing[0] * want[2],
                            facing[0] * want[1] - facing[1] * want[0]};
        const float kv = k[0] * shot[0] + k[1] * shot[1] + k[2] * shot[2];
        const float kxv[3] = {k[1] * shot[2] - k[2] * shot[1], k[2] * shot[0] - k[0] * shot[2], k[0] * shot[1] - k[1] * shot[0]};
        float out[3];
        for (int i = 0; i < 3; ++i)
            out[i] = from[i] + shot[i] * c + kxv[i] + k[i] * kv / (1.0f + c);
        if (std::isfinite(out[0] + out[1] + out[2]))
            std::memcpy(rdram + p2, out, 12);
        if (s_log)
            std::fprintf(stderr, "[freeaim] f=%llu shot from=(%.2f,%.2f,%.2f) to=(%.2f,%.2f,%.2f) -> (%.2f,%.2f,%.2f) aim=(%.2f,%.2f,%.2f)\n",
                         (unsigned long long)frame, from[0], from[1], from[2], to[0], to[1], to[2], out[0], out[1], out[2],
                         aim.aimPoint[0], aim.aimPoint[1], aim.aimPoint[2]);
    }

    void vcsLineOfSightTrace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

    // CWorld::ProcessLineOfSight (0x1908C0): free aim shots, and the
    // PS2X_VCS_LOS_TRACE caller report.
    void vcsLineOfSightHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 31) == 0x002D08B8u)
            vcsFreeAimShot(rdram, ctx, runtime);
        static const bool s_trace = std::getenv("PS2X_VCS_LOS_TRACE") != nullptr;
        if (s_trace)
            vcsLineOfSightTrace(rdram, ctx, runtime);
        else
            g_vcsOrigLineOfSight(rdram, ctx, runtime);
    }

    void vcsLineOfSightTrace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        struct Site
        {
            uint64_t calls = 0;
            float from[3] = {}, to[3] = {};
        };
        static std::map<uint32_t, Site> s_sites;
        static uint64_t s_lastReport = 0;
        const uint32_t ra = getRegU32(ctx, 31);
        Site &site = s_sites[ra];
        ++site.calls;
        const uint32_t p1 = getRegU32(ctx, 4), p2 = getRegU32(ctx, 5);
        if (p1 >= 0x1000u && p1 + 12u <= PS2_RAM_SIZE && p2 >= 0x1000u && p2 + 12u <= PS2_RAM_SIZE)
        {
            std::memcpy(site.from, rdram + p1, 12);
            std::memcpy(site.to, rdram + p2, 12);
        }
        const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        if (frame >= s_lastReport + 600u)
        {
            s_lastReport = frame;
            for (const auto &[addr, entry] : s_sites)
                std::fprintf(stderr, "[los] f=%llu ra=0x%x calls=%llu from=(%.1f,%.1f,%.1f) to=(%.1f,%.1f,%.1f)\n",
                             (unsigned long long)frame, addr, (unsigned long long)entry.calls, entry.from[0], entry.from[1],
                             entry.from[2], entry.to[0], entry.to[1], entry.to[2]);
            s_sites.clear();
        }
        g_vcsOrigLineOfSight(rdram, ctx, runtime);
    }

    // PS2X_CAM_TRACE=1: which CCam CCam::Process (0x294540) runs, and its
    // mode, whenever either changes (reverse engineering aid).
    PS2Runtime::RecompiledFunction g_vcsOrigCamProcess = nullptr;
    void vcsCamProcessTrace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t cam = getRegU32(ctx, 4);
        static uint32_t s_lastCam = 0;
        static uint16_t s_lastMode = 0xFFFFu;
        uint16_t mode = 0;
        if (cam >= 0x00100000u && cam + 2u <= PS2_RAM_SIZE)
            std::memcpy(&mode, rdram + cam, 2);
        if (cam != s_lastCam || mode != s_lastMode)
        {
            s_lastCam = cam;
            s_lastMode = mode;
            std::fprintf(stderr, "[camtrace] f=%llu cam=0x%x mode=%u\n",
                         (unsigned long long)g_ps2PresentedFrameCounter.load(std::memory_order_relaxed), cam, mode);
        }
        g_vcsOrigCamProcess(rdram, ctx, runtime);
    }

    // ---- 60 fps (experimental, "60 FPS" setting / fps60=1) -------------------
    // Same mechanism as LCS (see lcsVBlankCounter60): VCS's VBlank handler at
    // 0x00370300 advances the main-loop counter (0x00488EA0) and the eight
    // per-VBlank callbacks only for cause 2 (`bne a0,2` at 0x00370314), and the
    // game waits two counts a frame. Every entry is passed as cause 2: the
    // recompiled form of PCSX2's "60 FPS" patch for this disc (asasega,
    // pcsx2_patches SLUS-21590_4F32A11F: 0x00370314 -> 00000000).
    // PS2X_60FPS=0/1 forces it either way.
    PS2Runtime::RecompiledFunction g_vcsOrigVBlankCounter = nullptr;

    void vcsVBlankCounter60(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const char *s_env = std::getenv("PS2X_60FPS");
        if (s_env != nullptr ? std::atoi(s_env) != 0 : ps2HostSettings().fps60)
            SET_GPR_U32(ctx, 4, 2u);
        g_vcsOrigVBlankCounter(rdram, ctx, runtime);
    }

    // Scripts that change a value every time they run instead of by the clock;
    // at 60 fps they ran twice as fast (player report 241471: Boomshine Blowout
    // could not be finished). Their steps are halved there: a constant whose
    // half fits its place is halved, a shorter one counts every second pass,
    // and where it is a limit (of passes, or of a sum of a running clock) the
    // limit is doubled. script_steps_*.inc has the places. All steps of a
    // mission are compared first, so nothing else is touched.
    // Called once every pass of the main loop, like the scripts.
    struct MissionStep
    {
        uint32_t at; // from the mission's start
        uint8_t codeSize, size, code[8], full[4], even[4], odd[4];
    };

    void missionSteps60(uint8_t *mission, std::span<const std::span<const MissionStep>> missions, bool sixty, bool odd)
    {
        for (const std::span<const MissionStep> steps : missions)
        {
            const bool loaded = std::all_of(steps.begin(), steps.end(), [&](const MissionStep &step) {
                const uint8_t *at = mission + step.at, *value = at + step.codeSize;
                return std::memcmp(at, step.code, step.codeSize) == 0 &&
                       (std::memcmp(value, step.full, step.size) == 0 || std::memcmp(value, step.even, step.size) == 0 ||
                        std::memcmp(value, step.odd, step.size) == 0);
            });
            if (!loaded)
                continue;
            for (const MissionStep &step : steps)
                std::memcpy(mission + step.at + step.codeSize, !sixty ? step.full : odd ? step.odd : step.even, step.size);
        }
    }

    bool vcsSixty()
    {
        static const char *s_env = std::getenv("PS2X_60FPS");
        return s_env != nullptr ? std::atoi(s_env) != 0 : ps2HostSettings().fps60;
    }

    void vcsMissionSteps60(uint8_t *rdram)
    {
#include "script_steps_vcs.inc"
        static bool s_odd = false;
        s_odd = !s_odd;
        missionSteps60(rdram + 0x01DE7C00u + 0x3CAE3u, kMissions, vcsSixty(), s_odd); // after the main script
    }

    // The script commands that turn an object to an angle (0x20B) or slide it
    // or a vehicle to a place (0x20C, 0x4F1) move it by their last numbers each
    // time they run, and every script runs them once a pass: doors and gates
    // took half the time at 60 fps, and the plane of GON_C4 rolled off at twice
    // the speed. The numbers are read by 0x254B90 into 0x50DEF8.
    PS2Runtime::RecompiledFunction g_vcsOrigCollect = nullptr;
    void vcsCollect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kTurn = 0x0030DB54u, kSlide = 0x0030E348u, kSlideVehicle = 0x0030EB6Cu, kNumbers = 0x0050DEF8u;
        const uint32_t returnPc = getRegU32(ctx, 31);
        g_vcsOrigCollect(rdram, ctx, runtime);
        if ((returnPc != kTurn && returnPc != kSlide && returnPc != kSlideVehicle) || ctx->pc != returnPc || !vcsSixty())
            return;
        for (uint32_t i = returnPc == kTurn ? 2u : 4u; i <= (returnPc == kTurn ? 2u : 6u); ++i)
        {
            float step = 0.0f;
            std::memcpy(&step, rdram + kNumbers + 4u * i, 4);
            step *= 0.5f;
            std::memcpy(rdram + kNumbers + 4u * i, &step, 4);
        }
    }

    // ---- The black screen after loading a save -------------------------------
    // From a loaded save until the script fades in, the main loop (0x0021E950)
    // skips the drawing (0x00486DE4, or 0x00486E20) and with it the only wait
    // for the display: it runs as fast as the CPU lets it. CTimer::Update
    // (0x002F4960) counts whole milliseconds and drops the rest, so a pass of
    // under a millisecond stops the clock the script waits on, and the faster
    // the computer, the longer the screen stays black (0.74 ms a pass: 0.09 s
    // of game time a second; 1.5 s became 5 to 45). The world meanwhile takes
    // its smallest step (0.5) every pass, 13 times too much. A pass that drew
    // nothing waits for the next VBlank like one that did.
    PS2Runtime::RecompiledFunction g_vcsOrigTimerUpdate = nullptr;

    void vcsTimerUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static bool s_waited = false;
        if (getRegU32(ctx, 31) == 0x0021ED38u) // the call at the end of a main loop pass
        {
            uint32_t skipA = 0u, skipB = 0u;
            std::memcpy(&skipA, rdram + 0x00486E20u, 4);
            std::memcpy(&skipB, rdram + 0x00486DE4u, 4);
            s_waited = !s_waited && (skipA | skipB) != 0u;
            if (s_waited)
                runtime->eeWaitVSyncTicks(1u, 0x002F4960u); // comes back in here
            vcsMissionSteps60(rdram);
        }
        g_vcsOrigTimerUpdate(rdram, ctx, runtime);
    }

    void gpsInstallHooks(PS2Runtime &runtime, bool vcs); // GPS route (defined with the LCS overrides)
    void vcsInstallRoadSearch(PS2Runtime &runtime);      // likewise

    // The criminal rating, the way both games add it up for their Stats page (VCS
    // 0x28B0D0, LCS 0x231970); neither keeps it anywhere, so the achievement set asks
    // for it here. The games also take the cheat count off it, but with cheats
    // nothing unlocks anyway.
    struct RatingAt
    {
        uint32_t base, busted, wasted, aircraft, points[5], fired, hit, made, total, player, money;
    };
    constexpr RatingAt kVcsRating{0x004CD4C0u, 0x004CD398u, 0x004CD394u, 0x004CD464u,
                                  {0x004CD484u, 0x004CD488u, 0x004CD494u, 0x004CD48Cu, 0x004CD498u},
                                  0x004CD460u, 0x004CD474u, 0x004CD18Cu, 0x004CD190u, 0x004CD128u, 0x004E49CCu};
    constexpr RatingAt kLcsRating{0x003D9F10u, 0x003D9BE8u, 0x003D9BE4u, 0x003D9E54u,
                                  {0x003D9E90u, 0x003D9E98u, 0x003D9E9Cu, 0x003D9EA0u, 0x003D9EA4u},
                                  0x003D9E50u, 0x003D9E5Cu, 0x003D9E58u, 0x003D9FA4u, 0x003D9BC8u, 0x00408EFCu};

    uint32_t criminalRating(const uint8_t *rdram, const RatingAt &at)
    {
        const auto word = [rdram](uint32_t a) { return int64_t(static_cast<int32_t>(vcsRead32(rdram, a))); };
        const auto real = [rdram](uint32_t a) {
            float v = 0.0f;
            std::memcpy(&v, rdram + a, sizeof(v));
            return v;
        };
        int64_t rating = word(at.base) - 3 * word(at.busted) - 3 * word(at.wasted) + 30 * word(at.aircraft) +
                         word(at.money + rdram[at.player] * 0x190u) / 5000;
        for (const uint32_t points : at.points)
            rating += word(points);
        if (const int64_t fired = word(at.fired); fired > 100)
            rating += int64_t(float(word(at.hit)) / float(fired) * 500.0f);
        if (const float total = real(at.total); total > 0.0f)
            rating += int64_t(real(at.made) / total * 1000.0f);
        return static_cast<uint32_t>(std::clamp<int64_t>(rating, 0, 0x7FFFFFFF));
    }

    // The achievement sets' values: 0 (0x2000000 in a condition) is the criminal
    // rating, 1 to 4 (0x2000004...) the hidden mission challenges, in their table's order.
    uint32_t vcsAchievementValue(const uint8_t *rdram, uint32_t index)
    {
        return index == 0u ? criminalRating(rdram, kVcsRating) : g_vcsChallenges.value(index - 1u);
    }
    uint32_t lcsAchievementValue(const uint8_t *rdram, uint32_t index)
    {
        return index == 0u ? criminalRating(rdram, kLcsRating) : g_lcsChallenges.value(index - 1u);
    }

    void applyGtaVcsUs(PS2Runtime &runtime)
    {
        ps2AchievementsSetValues(&vcsAchievementValue);
        g_gsStoriesPostPasses.store(true, std::memory_order_relaxed);
        g_ps2DiscSpeed.store(100u, std::memory_order_relaxed); // districts load in one go, with the game stopped
        gpsInstallHooks(runtime, true);
        vcsInstallAutosave(runtime);
        {
            const auto handler = runtime.lookupFunction(0x00370300u);
            if (handler != &vcsVBlankCounter60)
                g_vcsOrigVBlankCounter = handler;
            if (g_vcsOrigVBlankCounter && runtime.replaceFunction(0x00370300u, &vcsVBlankCounter60))
                g_ps2Fps60Available.store(true, std::memory_order_relaxed);
        }
        if ((g_vcsOrigTimerUpdate = runtime.lookupFunction(0x002F4960u)))
            runtime.replaceFunction(0x002F4960u, &vcsTimerUpdate);
        g_vcsOrigCollect = runtime.lookupFunction(0x00254B90u);
        runtime.replaceFunction(0x00254B90u, &vcsCollect);
        if (std::getenv("PS2X_CAM_TRACE") && (g_vcsOrigCamProcess = runtime.lookupFunction(0x00294540u)))
            runtime.replaceFunction(0x00294540u, &vcsCamProcessTrace);
        if ((g_vcsOrigFollowPedCam = runtime.lookupFunction(0x0029DAB0u)))
            runtime.replaceFunction(0x0029DAB0u, &vcsFollowPedCam);
        if ((g_vcsOrigFollowCarCam = runtime.lookupFunction(0x0029FAF0u)))
            runtime.replaceFunction(0x0029FAF0u, &vcsFollowCarCam);
        if ((g_vcsOrigAfterCamProcess = runtime.lookupFunction(0x002A2ED0u)))
            runtime.replaceFunction(0x002A2ED0u, &vcsAfterCamProcess);
        if ((g_vcsOrigFindSymbol = runtime.lookupFunction(0x003E5E58u)))
            runtime.replaceFunction(0x003E5E58u, &vcsFindSymbol);
        if (g_vcsOrigFindSymbol && (g_vcsOrigDrawSymbol = runtime.lookupFunction(0x00261AF8u)))
            runtime.replaceFunction(0x00261AF8u, &vcsDrawSymbol);
        if ((g_vcsOrigFrameUpdate = runtime.lookupFunction(0x001B4688u)))
            runtime.replaceFunction(0x001B4688u, &vcsFrameUpdate);
        if ((g_vcsOrigSetViewWindow = runtime.lookupFunction(0x0018F2D8u)))
            runtime.replaceFunction(0x0018F2D8u, &vcsSetViewWindow);
        if ((g_vcsOrigSetFarClip = runtime.lookupFunction(0x0018F400u)))
            runtime.replaceFunction(0x0018F400u, &vcsSetFarClip);
        ps2_game_overrides::detail::storiesDrawBuffersInstall(runtime, 0x00317C38u, 0x00272268u, 0x00317A44u);
        if ((g_storiesOrigSetFog = runtime.lookupFunction(0x002F6008u)))
            runtime.replaceFunction(0x002F6008u, &storiesSetFog);
        if ((g_wideView.setFov = runtime.lookupFunction(0x002653E0u)))
            runtime.replaceFunction(0x002653E0u, &wideSetFov<0x0037ADDCu, 0x006F4D14u>);
        if ((g_wideView.spriteCoors = runtime.lookupFunction(0x003FB610u)))
            runtime.replaceFunction(0x003FB610u, &wideSpriteCoors);
        VcsWorldLod<0x003A52F8u, StoriesSelector::FromDistance>::install(runtime);
        VcsWorldLod<0x003A5380u, StoriesSelector::LargestDistance>::install(runtime);
        VcsWorldLod<0x003A53E0u, StoriesSelector::Last>::install(runtime);
        // After the LOD hooks: the limit test goes through the scaled distance.
        rangeInstall(runtime, {.transformReturn = 0x0035EA18u, .limitTestReturn = 0x0035F5ECu, .listCounts = {0x004CD598u, 0x004CD59Cu, 0x004CD5A0u}},
                     0x00175338u, 0x003A5380u, 0x0035EFD8u, &rangeEntityVisibility);
        vcsInstallRoadSearch(runtime);
        ScaleGenerationBefore<0x00433008u, 0x006F4CA0u>::install(runtime);
        ScaleGenerationBefore<0x002AFE80u, 0x006F4CA0u>::install(runtime);
        ScaleGenerationBefore<0x002B0070u, 0x006F4CA0u>::install(runtime);
        KeepPedestriansLonger<0x002B0200u, 0x006F4CA0u>::install(runtime);
        StoriesSpawnHook<kVcsCars>::install(runtime, 0x00430290u);
        StoriesSpawnHook<kVcsPeds>::install(runtime, 0x002B17A8u);
        KeepNearest<0x0043B4A0u, 0x00433274u, 1u, 0x00487A98u, 0x006F44D0u, 0x006F4534u>::install(runtime);
        KeepNearest<0x001FFA80u, 0x002B0CDCu, 0u, 0x00487A94u, 0x006F44D0u, 0x006F4534u>::install(runtime);
        PoolSearchInside<0x004716A8u, 0x00472E68u, 0x00473108u, 0x00473CE0u, 0x004767B0u, 0x00478BF0u, 0x0047E7A0u, 0x0047E858u,
                         0x0047ED00u>::install(runtime);
        ScriptRoomHook<kVcsPedRoom>::install(runtime);
        ScriptRoomHook<kVcsSeatRoom>::install(runtime);
        ScriptRoomHook<kVcsCarRoom>::install(runtime);
        if ((g_vcsOrigLineOfSight = runtime.lookupFunction(0x001908C0u)))
            runtime.replaceFunction(0x001908C0u, &vcsLineOfSightHook);
        runtime.padBackend().setFreeAimProbe(&vcsFreeAimWeapon, runtime.memory().getRDRAM());
        g_vcsReapplyMoveAnims = runtime.lookupFunction(0x00231A80u);
        for (const auto &[address, original, hook] :
             std::initializer_list<std::tuple<uint32_t, PS2Runtime::RecompiledFunction *, PS2Runtime::RecompiledFunction>>{
                 {0x002864A8u, &g_vcsOrigTargetHeld, &vcsTargetHeld},
                 {0x00286E30u, &g_vcsOrigFreeAimTap, &vcsFreeAimTap},
                 {0x0037C488u, &g_vcsOrigWeaponCamera, &vcsWeaponCamera},
                 {0x002343E0u, &g_vcsOrigMoveAimEntity, &vcsMoveAimEntity},
                 {0x00319058u, &g_vcsOrigAimMarks, &vcsAimMarks},
                 {0x0023A538u, &g_vcsOrigAimRoots, &vcsAimRoots},
                 {0x002A2E30u, &g_vcsOrigMouseCamera, &vcsMouseCamera},
                 {0x0040D478u, &g_vcsOrigCamNoRain, &vcsCamNoRain},
                 {0x00237048u, &g_vcsOrigChangeWeapon, &vcsChangeWeapon},
                 {0x00237818u, &g_vcsOrigMoveGroup, &vcsMoveGroup},
                 {0x0024E468u, &g_vcsOrigTurnBone, &vcsTurnBone},
                 {0x001F24F0u, &g_vcsOrigWalkWay, &vcsWalkWay},
                 {0x001F1D38u, &g_vcsOrigWalkStep, &vcsWalkStep},
                 {0x002159A8u, &g_vcsOrigFindAnim, &vcsFindAnim},
                 {0x00154D10u, &g_vcsOrigUpdateAnims, &vcsUpdateAnims},
                 {0x002EE6F0u, &g_vcsOrigPointGun, &vcsPointGun},
                 {0x0023A420u, &g_vcsOrigFaceTarget, &vcsFaceTarget}})
            if ((*original = runtime.lookupFunction(address)))
                runtime.replaceFunction(address, hook);

        runtime.padBackend().setVehicleProbe(&vcsPlayerInVehicle, runtime.memory().getRDRAM());
        runtime.padBackend().setForkliftProbe(&vcsPlayerInForklift);
        // The menu probe (window thread, every pad read) also takes the radio
        // wheel's station icons while the pause menu is open: the game itself
        // is paused then, and its hooks may not run (vcsCaptureRadioIcons).
        runtime.padBackend().setMenuProbe(
            [](const uint8_t *rdram)
            {
                const bool open = vcsPauseMenuOpen(rdram);
                static bool s_wasOpen = false;
                if (open != s_wasOpen && std::getenv("PS2X_RADIO_TRACE") != nullptr)
                    std::cerr << "[radio wheel] pause menu " << (open ? "opened" : "closed") << std::endl;
                s_wasOpen = open;
                static const bool s_always = std::getenv("PS2X_RADIO_ICON_SCAN_ALWAYS") != nullptr;
                if (open || s_always)
                    vcsCaptureRadioIcons(rdram);
                return open;
            },
            runtime.memory().getRDRAM());
        runtime.padBackend().setCutsceneProbe(&vcsInCutscene, runtime.memory().getRDRAM());
        // Cutscene dialogue stays with the animation (see g_ps2AudioFollowsGameClock).
        g_ps2AudioFollowsGameClock = [](const uint8_t *rdram)
        {
            // In-engine cutscenes only: the FMV movies are paced by their own
            // audio already (vcsInCutscene also counts a recent movie picture).
            uint32_t value = 0;
            std::memcpy(&value, rdram + 0x006F4D14u, 4);
            return value != 0u;
        };
        g_vcsFnRadioEntity = runtime.lookupFunction(0x001B5768u);
        // Radio wheel: the stations in the game's order (GXT FEA_FM0..8);
        // the silent slot 9 is Custom Soundtracks or Radio Off.
        {
            static const char *const kStations[] = {"Flash FM",     "V-Rock",       "Paradise FM",
                                                    "VCPR",         "VCFL Radio",   "The Wave 103",
                                                    "Fresh 105 FM", "Espantoso",    "Emotion 98.3"};
            Ps2RadioWheelGame wheel;
            wheel.stations = kStations;
            wheel.count = 9;
            wheel.iconKey = "vcs";
            // Cheats (F2 > Cheats, or typed): the PS2 combos (Grand Theft Wiki,
            // Cheats_in_GTA_Vice_City_Stories, PS2 table), words from the PC
            // Vice City where one fits. "Pedestrians attack" ends in a bare
            // "R" there, read as R1.
            static const Ps2Cheat kVcsCheats[] = {
                {"Weapons (tier 1)", "THUGSTOOLS", "left,right,cross,up,down,square,left,right"},
                {"Weapons (tier 2)", "PROFESSIONALTOOLS", "left,right,square,up,down,triangle,left,right"},
                {"Weapons (tier 3)", "NUTTERTOOLS", "left,right,triangle,up,down,circle,left,right"},
                {"Full health", "ASPIRINE", "up,down,left,right,circle,circle,l1,r1"},
                {"Armour", "PRECIOUSPROTECTION", "up,down,left,right,square,square,l1,r1"},
                {"$250,000", "DOLLADOLLA", "up,down,left,right,cross,cross,l1,r1"},
                {"Never wanted", "LEAVEMEALONE", "up,right,triangle,triangle,down,left,cross,cross"},
                {"Raise wanted level", "YOUWONTTAKEMEALIVE", "up,right,square,square,down,left,circle,circle"},
                {"Sunny weather", "ALOVELYDAY", "left,down,r1,l1,right,up,left,circle"},
                {"Clear weather", "APLEASANTDAY", "left,down,r1,l1,right,up,left,cross"},
                {"Overcast weather", "ABITDRIEG", "left,down,l1,r1,right,up,left,square"},
                {"Rainy weather", "CATSANDDOGS", "left,down,l1,r1,right,up,left,triangle"},
                {"Foggy weather", "CANTSEEATHING", "left,down,triangle,cross,right,up,left,l1"},
                {"Faster game time", "LIFEISPASSINGMEBY", "r1,l1,l1,down,up,cross,down,l1"},
                {"Faster gameplay", "ONSPEED", "left,left,r1,r1,up,triangle,down,cross"},
                {"Slower gameplay", "BOOOOOORING", "left,left,circle,circle,down,up,triangle,cross"},
                {"Spawn Rhino tank", "PANZER", "up,l1,down,r1,left,l1,right,r1"},
                {"Spawn Trashmaster", "RUBBISHCAR", "down,up,right,triangle,l1,triangle,l1,triangle"},
                {"Destroy all cars", "BIGBANG", "l1,r1,r1,left,right,square,down,r1"},
                {"Perfect handling", "GRIPISEVERYTHING", "down,left,up,l1,r1,triangle,circle,cross"},
                {"Chrome traffic", "CHROMEPLATED", "right,up,left,down,triangle,triangle,l1,r1"},
                {"Traffic avoids you", "OUTOFMYWAY", "up,up,right,left,triangle,circle,circle,square"},
                {"Pedestrians attack you", "NOBODYLIKESME", "down,triangle,up,cross,l1,r1,l1,r1"},
                {"Pedestrians have weapons", "OURGODGIVENRIGHTTOBEARARMS", "up,l1,down,r1,left,circle,right,triangle"},
                {"Pedestrians riot", "FIGHTFIGHTFIGHT", "r1,l1,l1,down,left,circle,down,l1"},
                {"Pedestrians follow you", "FANNYMAGNET", "right,l1,down,l1,circle,up,l1,square"},
                {"Pedestrian gets in your vehicle", "HOPIN", "down,up,right,l1,l1,square,up,l1"},
                {"Commit suicide", "ICANTTAKEITANYMORE", "right,right,circle,circle,l1,r1,down,cross"},
            };
            storiesInstallCheats<0x002850D8u, 0x00283C60u, 0xA5u>(runtime);
            storiesInstallScope<kVcsScope>(runtime);
            retryWatchTexts(runtime, 0x003FB1A8u);
            ps2CheatsRegister(kVcsCheats, static_cast<int>(sizeof(kVcsCheats) / sizeof(kVcsCheats[0])));
            // Weapon wheel: pink icons with cyan highlights on light segments
            // (the VCS Definitive Edition's colours).
            {
                Ps2WeaponWheelGame weapons;
                weapons.read = &vcsWeaponSlots;
                weapons.name = &vcsWeaponName;
                weapons.showsAmmo = &vcsWeaponShowsAmmo;
                weapons.iconColour = 0xEB50A5;
                weapons.iconHighlight = 0x46D7EB;
                weapons.twoTone = true;
                ps2WeaponWheelRegister(weapons);
                const std::filesystem::path img = PS2Runtime::getIoPaths().cdRoot / "GTA3PS2.IMG";
                std::thread([img]()
                            {
                                std::vector<std::string> names;
                                for (const char *n : kVcsWeaponIcons)
                                    if (*n)
                                        names.push_back(n);
                                const auto start = std::chrono::steady_clock::now();
                                auto icons = ps2StoriesReadArchiveTextures(img, names, Ps2StoriesLayout::Vcs);
                                // The fist and remote grenade are HUD textures in GAME.DTZ.
                                for (auto &t : ps2StoriesReadTextures(img.parent_path() / "PS2" / "GAME.DTZ",
                                                                      {"fist", "gren_rem"}, Ps2StoriesLayout::Vcs))
                                    icons.push_back(std::move(t));
                                // The game's icons, plus the port's modern ones (weapon_icons/
                                // <Name>.png beside the runner: games/vcs/weapon_icons) and the
                                // player's own (config/weapon_icons/<Name>.png) when present.
                                const std::filesystem::path own = ps2ExecutableDirectory() / "weapon_icons";
                                const std::filesystem::path mine = ps2WeaponWheelPlayerIconFolder();
                                int ownCount = 0, mineCount = 0;
                                auto loadPng = [](const std::filesystem::path &path, int type, Ps2WeaponIconSource source)
                                {
                                    std::error_code ec;
                                    if (!std::filesystem::exists(path, ec))
                                        return false;
                                    Image image = LoadImage(path.string().c_str());
                                    if (image.data == nullptr)
                                        return false;
                                    ImageFormat(&image, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
                                    ps2WeaponWheelSetIcon(type, image.width, image.height,
                                                          static_cast<const uint8_t *>(image.data), source);
                                    UnloadImage(image);
                                    return true;
                                };
                                for (const auto &t : icons)
                                    for (int type = 0; type < static_cast<int>(sizeof(kVcsWeaponIcons) / sizeof(kVcsWeaponIcons[0])); ++type)
                                        if (t.name == kVcsWeaponIcons[type])
                                        {
                                            ps2WeaponWheelSetIcon(type, t.width, t.height, t.rgba.data());
                                            ps2WeaponWheelSetIconModKey(type, t.clutHash, t.gsBits);
                                            std::string file = vcsWeaponName(type);
                                            std::replace(file.begin(), file.end(), ' ', '_');
                                            ownCount += loadPng(own / (file + ".png"), type, Ps2WeaponIconSource::Port);
                                            mineCount += loadPng(mine / (file + ".png"), type, Ps2WeaponIconSource::Player);
                                        }
                                std::cerr << "[weapon wheel] " << ownCount << " modern icons, " << mineCount
                                          << " of the player's own (" << mine.string() << ")" << std::endl;

                                std::cerr << "[weapon wheel] " << icons.size() << " of " << names.size()
                                          << " weapon icons read from " << img.string() << " in "
                                          << std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now() - start)
                                                 .count()
                                          << " ms" << std::endl;
                            })
                    .detach();
            }
            wheel.current = []()
            {
                const uint32_t station = g_vcsRadioStation.load(std::memory_order_relaxed);
                if (station == 9u)
                    return ps2MusicStationRadioOff() ? kRadioWheelOff : kRadioWheelCustom;
                return station < 9u ? static_cast<int>(station) : -1;
            };
            ps2RadioWheelRegister(wheel);
        }
        // Its station logos: the frontend dictionary in PS2/GAME.DTZ holds
        // "radio_1".."radio_9" (stations 0..8). The pause-menu capture
        // (vcsCaptureRadioIcons) stays as the fallback.
        {
            std::vector<std::string> names;
            for (int n = 1; n <= 9; ++n)
                names.push_back("radio_" + std::to_string(n));
            storiesLoadWheelIcons(std::move(names), Ps2StoriesLayout::Vcs, std::filesystem::path("PS2") / "GAME.DTZ");
            // The station name in the radio's script font: "fancytext" in the
            // fonts dictionary of GAME.DTZ, a packed 256x256 sheet. Glyph boxes
            // measured from the sheet (rows of 30-31 px; joined letters overlap
            // by a pixel; punctuation padded so it does not read as a stroke).
            static const Ps2RadioWheelGlyph kFancyText[] = {
                {'!', 8, 4, 9, 15, 2, 0, -1}, {'"', 23, 5, 7, 4, 3, 0, -1}, {'$', 31, 3, 13, 17, 1, 0, -1}, {'%', 47, 4, 12, 17, 2, 0, -1},
                {'\'', 65, 5, 4, 4, 3, 0, -1}, {'+', 72, 7, 9, 9, 5, 0, -1}, {',', 82, 17, 4, 5, 15, 2, 2}, {'-', 88, 16, 6, 1, 14, 2, 2},
                {'.', 95, 17, 2, 3, 15, 2, 2}, {'0', 102, 4, 13, 15, 2, 0, -1}, {'1', 117, 5, 8, 14, 3, 0, -1}, {'2', 126, 5, 13, 13, 3, 0, -1},
                {'3', 140, 6, 12, 12, 4, 0, -1}, {'4', 153, 4, 13, 16, 2, 0, -1}, {'5', 167, 4, 15, 15, 2, 0, -1}, {'6', 183, 4, 12, 14, 2, 0, -1},
                {'7', 198, 5, 11, 13, 3, 0, -1}, {'8', 211, 4, 13, 15, 2, 0, -1}, {'9', 226, 4, 13, 15, 2, 0, -1}, {':', 240, 13, 3, 7, 11, 0, -1},
                {';', 246, 13, 4, 9, 11, 0, -1}, {'?', 4, 35, 14, 14, 3, 0, -1}, {'A', 19, 33, 14, 17, 1, 0, -1}, {'B', 35, 35, 15, 14, 3, 0, -1},
                {'C', 53, 34, 12, 15, 2, 0, -1}, {'D', 67, 35, 17, 14, 3, 0, -1}, {'E', 85, 34, 14, 16, 2, 0, -1}, {'F', 100, 34, 15, 19, 2, 0, -1},
                {'G', 117, 35, 13, 23, 3, 0, -1}, {'H', 133, 33, 18, 17, 1, 0, -1}, {'I', 153, 33, 11, 18, 1, 0, -1}, {'J', 165, 34, 13, 22, 2, 0, -1},
                {'K', 182, 33, 16, 17, 1, 0, -1}, {'L', 199, 33, 17, 17, 1, 0, -1}, {'M', 217, 37, 23, 12, 5, 0, -1}, {'N', 1, 67, 18, 12, 5, 0, -1},
                {'O', 21, 64, 14, 15, 2, 0, -1}, {'P', 36, 64, 18, 15, 2, 0, -1}, {'Q', 57, 63, 13, 18, 1, 0, -1}, {'R', 74, 64, 16, 18, 2, 0, -1},
                {'S', 93, 64, 17, 17, 2, 0, -1}, {'T', 112, 63, 18, 16, 1, 0, -1}, {'U', 135, 64, 14, 15, 2, 0, -1}, {'V', 152, 64, 18, 15, 2, 0, -1},
                {'W', 171, 64, 20, 15, 2, 0, -1}, {'X', 192, 64, 17, 15, 2, 0, -1}, {'Y', 213, 64, 14, 23, 2, 0, -1}, {'Z', 228, 65, 15, 22, 3, 0, -1},
                {'`', 248, 68, 3, 3, 6, 0, -1}, {'a', 1, 102, 10, 7, 9, 0, -1}, {'b', 12, 94, 9, 15, 1, 0, -1}, {'c', 22, 102, 9, 7, 9, 0, -1},
                {'d', 32, 95, 13, 14, 2, 0, -1}, {'e', 46, 102, 9, 7, 9, 0, -1}, {'f', 56, 95, 11, 23, 2, 0, -1}, {'g', 68, 103, 11, 13, 10, 0, -1},
                {'h', 81, 94, 12, 15, 1, 0, -1}, {'i', 94, 98, 7, 11, 5, 0, -1}, {'j', 102, 97, 12, 23, 4, 0, -1}, {'k', 115, 95, 10, 14, 2, 0, -1},
                {'l', 126, 94, 10, 15, 1, 0, -1}, {'m', 137, 103, 15, 6, 10, 0, -1}, {'n', 153, 103, 12, 6, 10, 0, -1}, {'o', 166, 102, 7, 8, 9, 0, -1},
                {'p', 176, 102, 16, 15, 9, 0, -1}, {'q', 193, 102, 13, 20, 9, 0, -1}, {'r', 206, 102, 9, 7, 9, 0, -1}, {'s', 216, 102, 9, 8, 9, 0, -1},
                {'t', 226, 96, 15, 13, 3, 0, -1}, {'u', 242, 103, 13, 6, 10, 0, -1}, {'v', 1, 133, 10, 6, 10, 0, -1}, {'w', 12, 132, 12, 7, 9, 0, -1},
                {'x', 26, 132, 11, 7, 9, 0, -1}, {'y', 38, 133, 12, 13, 10, 0, -1}, {'z', 51, 132, 11, 14, 9, 0, -1},
            };
            const std::filesystem::path dtz = PS2Runtime::getIoPaths().cdRoot / "PS2" / "GAME.DTZ";
            std::thread([dtz]()
                        {
                            const auto fonts = ps2StoriesReadTextures(dtz, {"fancytext"});
                            if (!fonts.empty())
                                ps2RadioWheelSetFont(fonts[0].width, fonts[0].height, fonts[0].rgba.data(), kFancyText,
                                                     static_cast<int>(sizeof(kFancyText) / sizeof(kFancyText[0])), 30, 7);
                            std::cerr << "[radio wheel] name font " << (fonts.empty() ? "not found" : "read") << std::endl;
                        })
                .detach();
        }
        if ((g_vcsOrigWheelStationChange = runtime.lookupFunction(0x0018B8D8u)))
            runtime.replaceFunction(0x0018B8D8u, &vcsWheelStationChange);
        if ((g_vcsOrigRadioUpdate = runtime.lookupFunction(0x0018AAD8u)))
            runtime.replaceFunction(0x0018AAD8u, &vcsRadioUpdate);
        // NOTE: the game's own cycle already runs ... 8 -> the silent slot -> 0,
        // and that silent slot is now our Custom Soundtracks stop (its GXT name is
        // renamed once, see vcsKeepCustomName). Nothing is inserted into the
        // cycle, so every transition is one the game expects.
        // Custom Soundtracks: the music folder plays on the silent slot while in a
        // vehicle, the runtime's radio is not switched off, and the game's own
        // pause menu is closed (0x4CD2AC is set to 1 by the pause open/close
        // handlers at 0x2F4D64/0x2F4D70 on the START press). The music then
        // pauses and resumes with the game, on the same track.
        // Never during an in-engine cutscene: the station is remembered across
        // a new game started from the pause menu, and the opening cutscene puts
        // Vic in a vehicle - the music folder then played over the intro's own
        // song.
        ps2MusicStationSetQuery([](const uint8_t *rdram)
                                {
                                    uint32_t cutscene = 0;
                                    std::memcpy(&cutscene, rdram + 0x006F4D14u, 4);
                                    const uint32_t vehicle = findPlayerVehicle(rdram);
                                    // The "mission passed" tune (track 0x6E outside the radio): the game
                                    // stops its stations for it.
                                    if (rdram[0x004E41E0u + 0x577u] == 0u && rdram[0x004E41E0u + 0x575u] == 0x6Eu)
                                        return false;
                                    return g_vcsRadioStation.load(std::memory_order_relaxed) == 9u && vehicle != 0u &&
                                           vcsVehicleHasRadio(rdram, vehicle) && rdram[0x004CD2ACu] == 0u && cutscene == 0u;
                                });

        g_vcsOrigMovieFinished = runtime.lookupFunction(0x0031A6A8u);
        runtime.replaceFunction(0x0031A6A8u, &vcsMovieFinished);

        runtime.replaceFunction(0x0031A5D0u, &vcsMoviePushEndCode);

        runtime.replaceFunction(0x00448D70u, &vcsGifPkAddGsAD);
        runtime.replaceFunction(0x00448CC8u, &vcsGifPkCloseGifTag);

        // libcdvd sceCdLayerSearchFile/sceCdSearchFile (one function in this
        // build). Natively it binds the CDVDFSV search RPC (sid 0x80000597),
        // which no IOP module provides, so the game spins in sceSifBindRpc.
        ps2_game_overrides::bindAddressHandler(runtime, 0x0044E180u, "sceCdSearchFile");

        // libmpeg sceMpegIsEnd (`return mpeg->sys->active == 0`): the HLE decoder never
        // updates that internal field, so route it to the HLE end-of-stream check.
        ps2_game_overrides::bindAddressHandler(runtime, 0x00452F68u, "sceMpegIsEnd");
        // The movie player stops taking audio once the file has been read, so
        // demux must not run ahead of the soundtrack (logo / intro audio tails).
        ps2_stubs::setMpegAudioThrottle(16u);
        ps2_stubs::setMpegClearScreenAfterMovie(448u);

        vcsInstallCallCounters(runtime);
    }
}

namespace ps2_game_overrides
{
    // Called from the present path, once per presented frame. The anonymous
    // namespace above is at file scope, so this needs its own namespace block to
    // match the declaration the runtime sees.
    void publishCameraFrame(const uint8_t *rdram)
    {
        if (g_lcsCamera)
        {
            g_ps2Camera = lcsReadCamera(rdram);
            g_ps2CameraFrame.store(g_ps2PresentedFrameCounter.load(std::memory_order_relaxed),
                                   std::memory_order_relaxed);
            return;
        }
        vcsPublishCamera(rdram, g_vcsViewWindowX, g_vcsViewWindowY);
    }

    bool readCamera(const uint8_t *rdram, Ps2CameraState &out)
    {
        if (g_lcsCamera)
        {
            out = lcsReadCamera(rdram);
            return out.valid;
        }
        out = vcsReadCamera(rdram, g_vcsViewWindowX, g_vcsViewWindowY);
        return out.valid;
    }

    // The cutscene flag, reachable from the runtime: the definition above is in
    // this file's anonymous namespace.
    bool isInCutscene(const uint8_t *rdram)
    {
        // LCS has its own flag (0x003D70CC, the one its pad probe uses); VCS's
        // address read in LCS memory was nonzero in gameplay, which silently
        // kept frame interpolation off for the whole of LCS.
        if (g_lcsCamera)
        {
            if (ps2_stubs::isMpegMovieActive(g_ps2PresentedFrameCounter.load(std::memory_order_relaxed)))
                return true;
            uint32_t running = 0;
            if (rdram != nullptr)
                std::memcpy(&running, rdram + 0x003D70CCu, 4);
            return running != 0u;
        }
        return vcsInCutscene(rdram);
    }
}

PS2_REGISTER_GAME_OVERRIDE("GTA Vice City Stories (SLUS_215.90)", "SLUS_215.90", 0x001DD6A0u, 0u, &applyGtaVcsUs)

namespace
{
    PS2Runtime::RecompiledFunction g_lcsOrigMovieFinished = nullptr;
    int g_lcsLastMovieFinishedState = -1;

    // ---- GPS route (prototype, PS2X_GPS_TARGET) ---------------------------
    //
    // A route from the player to a target over the game's own road network,
    // drawn on the radar and the pause map, as the Definitive Editions do.
    // Everything is the game's: the route search (0x147950, a DoPathSearch
    // with the classic arguments), the player's position (0x107408), the
    // radar's world->radar->screen transforms (0x118E88, 0x118A50) and the
    // filled-rectangle draw (0x3219C0). The hook is on the radar/map draw
    // (0x117C08, called from the HUD and the pause map) so the route is drawn
    // in the same pass, under the menus. Notes: docs/gps-research.md (LCS).
    // PS2X_GPS_TARGET=x,y,z or rel:dx,dy (from the player's position when
    // the route is first searched); PS2X_GPS_LOG=1 prints each search.
    PS2Runtime::RecompiledFunction g_lcsOrigRadarDraw = nullptr;
    // What the host overlay draws: route points in HUD units (NaN = a
    // break), the radar circle (centre x, y, radius), when it was published.
    struct GpsOverlay
    {
        std::vector<std::array<float, 3>> points; // x, y, line width (HUD units)
        float circle[3] = {};
        uint8_t color[4] = {219, 36, 38, 255}; // per game: LCS red, from the LCS logo (VCS: pink)
        std::vector<std::array<float, 3>> points2; // the map-target route, as points
        uint8_t color2[4] = {112, 99, 51, 255};
        std::chrono::steady_clock::time_point stamp{};
    };
    std::mutex g_gpsOverlayMutex;
    GpsOverlay g_gpsOverlay;        // what the host draws now (delayed, see lcsHudDrawGps)
    // When the game last drew its HUD: pausing (or any menu) stops it, and
    // the line goes with it within a quarter second.
    std::chrono::steady_clock::time_point g_gpsHudDrawnAt{};
    bool g_gpsOverlayHidden = false; // ... and whether the radar is flashed off then
    bool g_gpsRouteMarker = false; // which route lcsBlipPosition picks blips for (see lcsGpsRoute)
    struct LcsGps
    {
        bool parsed = false, envTarget = false, relative = false;
        float envPos[3] = {};                    // PS2X_GPS_TARGET (testing)
        bool haveTarget = false;
        float target[3] = {};                    // what the route leads to
        int32_t blip = -1;                       // the radar blip followed
        float routedTo[3] = {};                  // target of the current route
        std::vector<std::array<float, 4>> route; // road node positions, lanes of the link into it
        uint32_t frames = 0, lastSearch = 0;
        uint32_t blank = 0;   // frames in a row without a vehicle or a marker
        float arrivedFor[3] = {1e9f, 1e9f, 1e9f}; // the marker last arrived at
        // Off-road parts (gpsGridPath): from the last road node to the marker
        // (tail), and from the player to the first road node (approach).
        std::vector<std::array<float, 3>> tail, approach;
        float tailFor[3] = {1e9f, 1e9f, 1e9f}, approachFrom[3] = {1e9f, 1e9f, 1e9f};
        int32_t tailNode = -1;
        int32_t startOverride = -1; // the road node the approach reaches (the route starts there)
        bool onRoute = false; // the player is on the current route (by its first segments)
        // The marker's entrance once seen from close by: kept for that
        // marker so the end does not flip as collision streams.
        float endFor[3] = {1e9f, 1e9f, 1e9f};
        int32_t endNode = -1;
        // A new marker is followed once it has stayed: the taxi's script puts a
        // marker on a fare too far away and takes it off again the next moment.
        float followed[3] = {1e9f, 1e9f, 1e9f}, seenAt[3] = {1e9f, 1e9f, 1e9f};
        uint32_t seen = 0;
    } g_lcsGps;

    // The GPS runs on LCS and VCS (same engine, different builds). Per game:
    // the road graph's layout (CPathFind). LCS: object at *(0x3D0314),
    // nodes 0x14 bytes (int16 x/y/z /8 at +4, first link int16 +0xC, link
    // count +0x10 & 0xF), links u16 at *(paths+8), car nodes *(paths+0x18),
    // lanes via u16 per link at *(paths+0x10) into 12-byte car links at
    // *(paths+4), lanes byte +8. VCS (SLUS_215.90): object at *(0x487490)
    // (0x268880, its FindNodeClosestToCoors, is passed it), nodes 10 bytes
    // (int16 x/y /8 at +0/+2, int8 z at +4 (whole units, below zero
    // offset by -100), first link int16 +6, link count +8 & 0xF), links u16
    // at *(paths+0x7BA0), car nodes *(paths+0x10) (all nodes +0xC), lanes
    // via u16 per link at *(paths+8) into 4-byte car links at *(paths+4),
    // lanes byte +2. Notes: docs/gps-research.md (LCS workspace).
    struct GpsLayout
    {
        bool vcs;
        uint32_t pathsPtr, nodeSize, linksOff, carCountOff, linkToCarOff, carLinkSize, lanesByte;
    };
    constexpr GpsLayout kGpsLcs{false, 0x003D0314u, 0x14u, 0x8u, 0x18u, 0x10u, 12u, 8u};
    constexpr GpsLayout kGpsVcs{true, 0x00487490u, 10u, 0x7BA0u, 0x10u, 0x8u, 4u, 2u};
    const GpsLayout *g_gps = &kGpsLcs;

    void gpsNodePos(const uint8_t *rdram, uint32_t nodes, int32_t n, float out[3])
    {
        const uint8_t *e = rdram + nodes + static_cast<uint32_t>(n) * g_gps->nodeSize;
        int16_t p[3] = {};
        if (g_gps->vcs)
        {
            std::memcpy(p, e, 4);
            const int8_t z = static_cast<int8_t>(e[4]);
            out[2] = z >= 0 ? static_cast<float>(z) : static_cast<float>(z) - 100.0f;
        }
        else
        {
            std::memcpy(p, e + 4, 6);
            out[2] = p[2] * 0.125f;
        }
        out[0] = p[0] * 0.125f;
        out[1] = p[1] * 0.125f;
    }
    // First link index and link count of node n.
    void gpsNodeLinks(const uint8_t *rdram, uint32_t nodes, int32_t n, int16_t &first, int &count)
    {
        const uint8_t *e = rdram + nodes + static_cast<uint32_t>(n) * g_gps->nodeSize;
        std::memcpy(&first, e + (g_gps->vcs ? 6 : 0xC), 2);
        count = e[g_gps->vcs ? 8 : 0x10] & 0xF;
    }

    // LCS: cars far away follow the roads without physics, but one that is given
    // physics out there (0x00215898 keeps them up to 190 units times the
    // multiplier; the PS2 up to 190) has no ground loaded under it: it fell
    // through the road, into the water below, 366 units away. The game fades out
    // and deletes a car it marks with bit 59 of +0x250, after its own checks for
    // cars that scripts need; so mark those that fall beyond the PS2's distance.
    uint32_t lcsPlayerPed(const uint8_t *rdram);

    PS2Runtime::RecompiledFunction g_lcsOrigRemoveCar = nullptr;

    void lcsRemoveFallenCar(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr float kPs2Distance = 190.0f, kFalling = -0.15f; // units; units per 1/50 s
        constexpr uint64_t kFadeOut = 1ull << 59;
        const uint32_t car = getRegU32(ctx, 4) & PS2_RAM_MASK;
        const uint32_t ped = lcsPlayerPed(rdram);
        if (storiesTrafficDistance() > 1.0f && ped != 0u && car + 0x300u <= PS2_RAM_SIZE)
        {
            uint64_t state = 0, flags = 0;
            float at[2], me[2], fall = 0.0f;
            std::memcpy(&state, rdram + car + 0x40u, 8);
            std::memcpy(&flags, rdram + car + 0x250u, 8);
            std::memcpy(at, rdram + car + 0x30u, sizeof(at));
            std::memcpy(me, rdram + ped + 0x30u, sizeof(me));
            std::memcpy(&fall, rdram + car + 0x78u, 4);
            const float away = std::hypot(at[0] - me[0], at[1] - me[1]);
            if (((state >> 36) & 0x1Fu) == 3u /* physics */ && away > kPs2Distance && fall < kFalling && (flags & kFadeOut) == 0u)
            {
                flags |= kFadeOut;
                std::memcpy(rdram + car + 0x250u, &flags, 8);
            }
        }
        g_lcsOrigRemoveCar(rdram, ctx, runtime);
    }

    // Where cars may be created: every 32 / 64 frames CPathFind lists up to 250
    // car nodes within 340 (LCS) / 310 (VCS) units of the player, and the car
    // spawner looks among them for a road that crosses the wanted distance: 40
    // units, or 140 / 110 times the generation multiplier. Farther out than the
    // list reaches there is never one, and 250 is few for a dense area. With a
    // higher multiplier the list is made here, spread over the distances used.
    //   FindNodesWithinDistance(paths, &centre, cars, most = 250, u16 *out,
    //                           t1: disabled roads, 0, 1, radius) -> count
    struct RoadSearch
    {
        uint32_t listReturn;
        uint32_t generation; // TheCamera's generation multiplier
        float wanted;         // units at a multiplier of 1
        uint32_t flags;       // of a node (u16)
        uint32_t never, disabled; // flag bits: not for cars here / a switched-off road
        bool excludeDisabled; // what t1 != 0 means
    };
    constexpr RoadSearch kLcsRoads{0x00148780u, 0x0043BD64u, 140.0f, 0x10u, 0x0500u, 0x20u, true};
    constexpr RoadSearch kVcsRoads{0x002679F0u, 0x006F4CA0u, 110.0f, 0x8u, 0x0300u, 0x20u, false};
    PS2Runtime::RecompiledFunction g_origFindNodes = nullptr;

    template<const RoadSearch &Search>
    void storiesFindNodes(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // The full distance, also while an attempt uses a shorter one.
        const float multiplier = storiesTrafficDistance();
        const uint32_t paths = getRegU32(ctx, 4) & PS2_RAM_MASK, centre = getRegU32(ctx, 5) & PS2_RAM_MASK;
        const uint32_t out = getRegU32(ctx, 8) & PS2_RAM_MASK, most = getRegU32(ctx, 7);
        const uint32_t nodes = paths + g_gps->carCountOff + 4u <= PS2_RAM_SIZE ? vcsRead32(rdram, paths) & PS2_RAM_MASK : 0u;
        const uint32_t count = nodes != 0u ? vcsRead32(rdram, paths + g_gps->carCountOff) : 0u;
        // The stack argument asks for water nodes (boats): the game's own search.
        const uint32_t stack = getRegU32(ctx, 29) & PS2_RAM_MASK;
        const bool water = stack + 4u > PS2_RAM_SIZE || vcsRead32(rdram, stack) != 0u;
        if (getRegU32(ctx, 31) != Search.listReturn || water || !(multiplier > 1.0f) || most != 250u || out + 500u > PS2_RAM_SIZE ||
            centre + 8u > PS2_RAM_SIZE || count == 0u || count > 0x4000u || nodes + count * g_gps->nodeSize > PS2_RAM_SIZE)
        {
            g_origFindNodes(rdram, ctx, runtime);
            return;
        }
        float at[2];
        std::memcpy(at, rdram + centre, sizeof(at));
        const float wanted = Search.wanted * multiplier;
        const uint32_t skip = Search.never | (((getRegU32(ctx, 9) != 0u) == Search.excludeDisabled) ? Search.disabled : 0u);
        // A random choice (reservoir) of up to 70 near the player, 90 at medium
        // distance (places out of sight) and 90 around the full distance.
        static uint32_t s_random = 0x2545F491u;
        constexpr uint32_t kMost[3] = {70u, 90u, 90u};
        uint16_t chosen[3][90];
        uint32_t seen[3] = {};
        for (uint32_t n = 0; n < count; ++n)
        {
            uint16_t flags = 0;
            std::memcpy(&flags, rdram + nodes + n * g_gps->nodeSize + Search.flags, sizeof(flags));
            if ((flags & skip) != 0u)
                continue;
            float position[3];
            gpsNodePos(rdram, nodes, static_cast<int32_t>(n), position);
            const float distance = std::hypot(position[0] - at[0], position[1] - at[1]);
            int ring = -1;
            if (distance < 100.0f)
                ring = 0;
            else if (distance < wanted - 70.0f)
                ring = 1;
            else if (distance < wanted + 70.0f)
                ring = 2;
            if (ring < 0)
                continue;
            const uint32_t index = seen[ring]++;
            s_random = s_random * 1664525u + 1013904223u;
            const uint32_t slot = index < kMost[ring] ? index : (s_random >> 8) % (index + 1u);
            if (slot < kMost[ring])
                chosen[ring][slot] = static_cast<uint16_t>(n);
        }
        uint32_t written = 0;
        for (int ring = 0; ring < 3; ++ring)
        {
            const uint32_t have = std::min(seen[ring], kMost[ring]);
            std::memcpy(rdram + out + written * 2u, chosen[ring], have * 2u);
            written += have;
        }
        setReturnU32(ctx, written);
        ctx->pc = getRegU32(ctx, 31);
    }

    // LCS has the ground's collision in memory only near the player, so a car
    // far away finds none: it is not created, and one already driving (on its
    // road's curve, without physics) keeps the last height it found, 0 for a new
    // one. There the road's own height serves for both. (In VCS nearly every
    // spot tried at 330 units has its ground.)
    //   ProcessVerticalLine(point, colpoint, entity**, .., f12 = lower z) -> found
    PS2Runtime::RecompiledFunction g_origLcsVerticalLine = nullptr;

    void lcsVerticalLine(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t returnPc = getRegU32(ctx, 31);
        const bool create = returnPc == 0x00214180u;  // the second try, downwards
        const bool front = returnPc == 0x0021A474u, rear = returnPc == 0x0021A5B4u; // likewise
        const uint32_t point = getRegU32(ctx, 4) & PS2_RAM_MASK;
        g_origLcsVerticalLine(rdram, ctx, runtime);
        if (!(create || front || rear) || ctx->pc != returnPc || getRegU32(ctx, 2) != 0u || point + 12u > PS2_RAM_SIZE)
            return;
        float multiplier = 1.0f;
        std::memcpy(&multiplier, rdram + kLcsRoads.generation, sizeof(multiplier));
        if (!(multiplier > 1.0f))
            return;
        float at[3];
        std::memcpy(at, rdram + point, sizeof(at));
        if (create)
        {
            // $f20: the ground's height, 1e9 while none was found.
            if (ctx->f[20] > 9e8f)
                ctx->f[20] = at[2];
            return;
        }
        // $s0: the vehicle. Its autopilot has the road nodes it goes by.
        const uint32_t vehicle = getRegU32(ctx, 16) & PS2_RAM_MASK;
        const uint32_t paths = vcsRead32(rdram, kGpsLcs.pathsPtr) & PS2_RAM_MASK;
        if (vehicle + 0x294u > PS2_RAM_SIZE || paths == 0u || paths + 0x1Cu > PS2_RAM_SIZE)
            return;
        const uint32_t nodes = vcsRead32(rdram, paths) & PS2_RAM_MASK, count = vcsRead32(rdram, paths + kGpsLcs.carCountOff);
        if (nodes == 0u || count > 0x4000u || nodes + count * kGpsLcs.nodeSize > PS2_RAM_SIZE)
            return;
        constexpr uint32_t kRoute[3] = {0x168u, 0x160u, 0x164u}; // previous, current, next
        float road[3][3];
        for (uint32_t i = 0; i < 3u; ++i)
        {
            const uint32_t node = vcsRead32(rdram, vehicle + kRoute[i]);
            if (node >= count)
                return;
            gpsNodePos(rdram, nodes, static_cast<int32_t>(node), road[i]);
        }
        float nearest = 60.0f * 60.0f, height = 0.0f;
        bool found = false;
        for (uint32_t i = 0; i < 2u; ++i)
        {
            const float *a = road[i], *b = road[i + 1u];
            const float dx = b[0] - a[0], dy = b[1] - a[1], length = dx * dx + dy * dy;
            const float t = length > 0.0f ? std::clamp(((at[0] - a[0]) * dx + (at[1] - a[1]) * dy) / length, 0.0f, 1.0f) : 0.0f;
            const float x = a[0] + dx * t - at[0], y = a[1] + dy * t - at[1], distance = x * x + y * y;
            if (distance < nearest)
            {
                nearest = distance;
                height = a[2] + (b[2] - a[2]) * t;
                found = true;
            }
        }
        if (found)
            std::memcpy(rdram + vehicle + (front ? 0x28Cu : 0x290u), &height, sizeof(height));
    }

    // LCS accepts a place only if it is near the player along the roads: less
    // than 180 units for a car, 100 for a pedestrian. That keeps them off roads
    // close by that do not lead here, and rules out every place farther away.
    //   TestCoorsCloseness(paths, &place, 0 car / 1 pedestrian, &player) -> bool
    PS2Runtime::RecompiledFunction g_origLcsCoorsCloseness = nullptr;

    void lcsCoorsCloseness(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        float multiplier = 1.0f;
        std::memcpy(&multiplier, rdram + kLcsRoads.generation, sizeof(multiplier));
        const uint32_t place = getRegU32(ctx, 5) & PS2_RAM_MASK, player = getRegU32(ctx, 7) & PS2_RAM_MASK;
        if (multiplier > 1.0f && place + 8u <= PS2_RAM_SIZE && player + 8u <= PS2_RAM_SIZE)
        {
            float a[2], b[2];
            std::memcpy(a, rdram + place, sizeof(a));
            std::memcpy(b, rdram + player, sizeof(b));
            const bool pedestrian = (getRegU32(ctx, 6) & 0xFFu) != 0u;
            if (std::hypot(a[0] - b[0], a[1] - b[1]) > (pedestrian ? 60.0f : 140.0f))
            {
                setReturnU32(ctx, 1u);
                ctx->pc = getRegU32(ctx, 31);
                return;
            }
        }
        g_origLcsCoorsCloseness(rdram, ctx, runtime);
    }

    void vcsInstallRoadSearch(PS2Runtime &runtime)
    {
        if ((g_origFindNodes = runtime.lookupFunction(0x00269228u)))
            runtime.replaceFunction(0x00269228u, &storiesFindNodes<kVcsRoads>);
    }

    // The mission marker: radar blips are 75 entries of 0x50 bytes at
    // 0x3F6360 (0x117C08's loop): +0x4 type (1 car, 2 ped, 3 object, 4/5
    // coordinate, 6 pickup), +0x8 entity handle, +0xC position (coordinate
    // blips), +0x33 in use, +0x3E display (2/3 = on the radar), +0x40 sprite
    // (0 = plain marker), +0x42 hidden. Entities come from the pools as
    // 0x1162C0 does (handle -> 0x111FF8 cars, 0x112068 peds (their vehicle
    // when in one), 0x112030 objects; pool pointers at $gp-0x1404/-0x1408/
    // -0x13F8), position at entity+0x30.
    uint32_t lcsCallGuest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, uint32_t sp,
                          std::initializer_list<uint32_t> args, float f12 = 0.0f);
    bool lcsBlipPosition(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sp, int32_t i,
                         uint32_t playerVehicle, float out[3])
    {
        if (g_gps->vcs)
        {
            // VCS: the blips are in the radar object (*(0x48F548), as the
            // HUD passes it to the radar draw 0x113418), 75 entries of 0x30
            // bytes at +0x280: +0x0 colour, +0x4 type (as LCS), +0x8 handle,
            // +0x10 position, +0x20 a 64-bit flags word (bit 0 hidden, bit
            // 2 in use, bits 5-7 display: 2/3 on the radar), +0x29 sprite
            // (0 = plain marker). Entities (0x111C30): cars 0x4717D0 with
            // pool *(0x487A98), peds 0x471788 with *(0x487A94) (their
            // vehicle at +0x480 when 0x219D50 says they are in one: read
            // here as a vehicle pointer there), objects 0x471818 with
            // *(0x487AA4); position at entity+0x30.
            constexpr uint8_t kPlayerTargetSprite = 0x10u;
            constexpr uint32_t kBlipTableEnd = 0x280u + 75u * 0x30u;
            uint32_t radar = 0;
            std::memcpy(&radar, rdram + 0x0048F548u, 4);
            if (radar == 0u || radar > PS2_RAM_SIZE - kBlipTableEnd)
                return false;
            const uint8_t *v = rdram + radar + 0x280u + static_cast<uint32_t>(i) * 0x30u;
            uint64_t flags = 0;
            std::memcpy(&flags, v + 0x20, 8);
            const uint32_t display = static_cast<uint32_t>(flags >> 5) & 7u;
            const uint8_t sprite = g_gpsRouteMarker ? kPlayerTargetSprite : 0u;
            if ((flags & 4u) == 0u || (flags & 1u) != 0u || (display != 2u && display != 3u) || v[0x29] != sprite)
                return false;
            uint32_t type = 0, handle = 0;
            std::memcpy(&type, v + 4, 4);
            std::memcpy(&handle, v + 8, 4);
            if (type == 4u || type == 5u)
            {
                std::memcpy(out, v + 0x10, 12);
                return std::isfinite(out[0]) && std::isfinite(out[1]);
            }
            if (g_gpsRouteMarker || type < 1u || type > 3u)
                return false;
            static const uint32_t kPool[4] = {0, 0x00487A98u, 0x00487A94u, 0x00487AA4u};
            static const uint32_t kGetAt[4] = {0, 0x004717D0u, 0x00471788u, 0x00471818u};
            uint32_t pool = 0;
            std::memcpy(&pool, rdram + kPool[type], 4);
            if (pool == 0u || pool >= PS2_RAM_SIZE)
                return false;
            uint32_t ent = lcsCallGuest(rdram, ctx, runtime, kGetAt[type], sp, {pool, handle}, 0.0f);
            if (ent == 0u || ent >= PS2_RAM_SIZE - 0x1000u)
                return false;
            if (type == 2u && lcsCallGuest(rdram, ctx, runtime, 0x00219D50u, sp, {ent}, 0.0f) != 0u)
            {
                uint32_t veh = 0;
                std::memcpy(&veh, rdram + ent + 0x480u, 4);
                if (veh != 0u && veh < PS2_RAM_SIZE - 0x40u)
                    ent = veh;
            }
            if (ent == playerVehicle)
                return false;
            std::memcpy(out, rdram + ent + 0x30u, 12);
            return std::isfinite(out[0]) && std::isfinite(out[1]);
        }
        const uint8_t *e = rdram + 0x003F6360u + static_cast<uint32_t>(i) * 0x50u;
        int16_t display = 0, sprite = 0;
        std::memcpy(&display, e + 0x3E, 2);
        std::memcpy(&sprite, e + 0x40, 2);
        // Mission markers are plain (sprite 0); the player's map target is the
        // coordinate blip with sprite 0x31 ("Player Target", LCS).
        if (e[0x33] == 0u || e[0x42] != 0u || (display != 2 && display != 3) ||
            sprite != (g_gpsRouteMarker ? 0x31 : 0))
            return false;
        uint32_t type = 0, handle = 0;
        std::memcpy(&type, e + 4, 4);
        std::memcpy(&handle, e + 8, 4);
        if (type == 4u || type == 5u)
        {
            std::memcpy(out, e + 0xC, 12);
            return std::isfinite(out[0]) && std::isfinite(out[1]);
        }
        if (type < 1u || type > 3u)
            return false;
        // A full ambulance: the patients still waiting keep their markers, but the
        // next stop is the hospital (a coordinate). Vehicle: model +0x58, passengers
        // +0x21C, seats for them +0x220 (what the paramedic script compares).
        if (type == 2u && playerVehicle != 0u)
        {
            int16_t model = 0;
            std::memcpy(&model, rdram + playerVehicle + 0x58u, 2);
            if (model == 147 && rdram[playerVehicle + 0x21Cu] >= rdram[playerVehicle + 0x220u])
                return false;
        }
        const uint32_t gp = getRegU32(ctx, 28);
        static const uint32_t kPoolOff[4] = {0, 0x1404u, 0x1408u, 0x13F8u};
        static const uint32_t kGetAt[4] = {0, 0x00111FF8u, 0x00112068u, 0x00112030u};
        uint32_t pool = 0;
        std::memcpy(&pool, rdram + ((gp - kPoolOff[type]) & (PS2_RAM_SIZE - 1u)), 4);
        if (pool == 0u || pool >= PS2_RAM_SIZE)
            return false;
        uint32_t ent = lcsCallGuest(rdram, ctx, runtime, kGetAt[type], sp, {pool, handle}, 0.0f);
        if (ent == 0u || ent >= PS2_RAM_SIZE - 0x540u)
            return false;
        if (type == 2u)
        {
            uint32_t inVeh = 0, veh = 0;
            std::memcpy(&inVeh, rdram + ent + 0x538u, 4);
            std::memcpy(&veh, rdram + ent + 0x534u, 4);
            if (inVeh != 0u && veh != 0u && veh < PS2_RAM_SIZE - 0x40u)
                ent = veh;
        }
        if (ent == playerVehicle)
            return false; // e.g. "get in the car": nothing to drive to
        std::memcpy(out, rdram + ent + 0x30u, 12);
        return std::isfinite(out[0]) && std::isfinite(out[1]);
    }

    // Calls a game function: integer arguments in $a0-$a3,$t0-$t3, stack
    // arguments at the new $sp, one float in $f12. The caller owns the
    // scratch memory (above `sp`); returns $v0. The context is restored.
    uint32_t lcsCallGuest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t addr, uint32_t sp,
                          std::initializer_list<uint32_t> args, float f12)
    {
        static std::map<uint32_t, PS2Runtime::RecompiledFunction> s_fn;
        auto &fn = s_fn[addr];
        if (!fn)
        {
            fn = runtime->lookupFunction(addr);
            std::cerr << "[gps] lookup 0x" << std::hex << addr << std::dec << (fn ? " ok" : " MISSING") << std::endl;
        }
        if (!fn)
            return 0u;
        const R5900Context saved = *ctx;
        // Run to completion: no scheduler checkpoint may cut it short.
        runtime->eeScheduler().beginHostCall();
        static const int kRegs[8] = {4, 5, 6, 7, 8, 9, 10, 11};
        int i = 0;
        for (uint32_t a : args)
            if (i < 8)
            {
                const int reg = kRegs[i++]; // SET_GPR_U32 evaluates its register more than once
                SET_GPR_U32(ctx, reg, a);
            }
        SET_GPR_U32(ctx, 29, sp);
        ctx->f[12] = f12;
        fn(rdram, ctx, runtime);
        runtime->eeScheduler().endHostCall();
        const uint32_t ret = getRegU32(ctx, 2);
        *ctx = saved;
        return ret;
    }

    // CWorld::ProcessLineOfSight, buildings only (LCS 0x174538; VCS 0x1908C0,
    // the original under the free-aim hook): whether a..b is blocked, and
    // where (hit). Scratch above sp: 0x100..0x1A0.
    bool gpsBlocked(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sp, const float a[3],
                    const float b[3], float hit[3])
    {
        const uint32_t pA = sp + 0x100u, pB = sp + 0x110u, pCol = sp + 0x120u, pEnt = sp + 0x180u;
        const float a4[4] = {a[0], a[1], a[2], 0.0f}, b4[4] = {b[0], b[1], b[2], 0.0f};
        std::memcpy(rdram + pA, a4, 16);
        std::memcpy(rdram + pB, b4, 16);
        std::memset(rdram + pCol, 0, 0x60u);
        std::memset(rdram + sp, 0, 0x20u);
        const uint32_t one = 1u;
        std::memcpy(rdram + sp + 0x08u, &one, 4); // ignoreSeeThrough
        std::memcpy(rdram + sp + 0x10u, &one, 4); // ignoreSomeObjects
        bool blocked = false;
        if (!g_gps->vcs)
            blocked =
                (lcsCallGuest(rdram, ctx, runtime, 0x00174538u, sp, {pA, pB, pCol, pEnt, 1u, 0u, 0u, 0u}) & 0xFFu) != 0u;
        else if (static const bool s_freeAimLos = std::getenv("PS2X_GPS_LOS_FREEAIM") != nullptr; s_freeAimLos)
        {
            blocked = vcsLineOfSightBlocked(rdram, ctx, runtime, a, b, 0u, hit); // research: the free-aim helper
            if (blocked)
                std::memcpy(rdram + pCol, hit, 12);
        }
        else if (g_vcsOrigLineOfSight)
        {
            const R5900Context saved = *ctx;
            SET_GPR_U32(ctx, 29, sp);
            SET_GPR_U32(ctx, 4, pA);
            SET_GPR_U32(ctx, 5, pB);
            SET_GPR_U32(ctx, 6, pCol);
            SET_GPR_U32(ctx, 7, pEnt);
            SET_GPR_U32(ctx, 8, 1u);
            SET_GPR_U32(ctx, 9, 0u);
            SET_GPR_U32(ctx, 10, 0u);
            SET_GPR_U32(ctx, 11, 1u); // VCS: objects too
            runtime->eeScheduler().beginHostCall();
            g_vcsOrigLineOfSight(rdram, ctx, runtime);
            runtime->eeScheduler().endHostCall();
            blocked = (getRegU32(ctx, 2) & 0xFFu) != 0u;
            *ctx = saved;
        }
        std::memcpy(hit, rdram + pCol, 12);
        return blocked;
    }

    // The ground under (x, y): a ray straight down from 40 units above
    // zGuess. Height of the hit and the collision point's bytes at +0x20..
    // +0x23 (surface/piece of each side). False when nothing is hit.
    bool gpsGround(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sp, float x, float y, float zGuess,
                   float &z, uint8_t surf[4])
    {
        if (g_gps->vcs)
        {
            // VCS CWorld::ProcessVerticalLine (0x1921A0, as the ground finder
            // 0x1967F8 calls it): (&point, $f12 = end z, &colPoint,
            // &entity, buildings, vehicles, peds, objects, dummies; three
            // zero words on the stack). ProcessLineOfSight does not see the
            // ground or the buildings here (probed in the first mission's
            // base: no hits at all).
            const uint32_t pP = sp + 0x100u, pCol = sp + 0x120u, pEnt = sp + 0x180u;
            const float p4[4] = {x, y, zGuess + 40.0f, 0.0f};
            std::memcpy(rdram + pP, p4, 16);
            std::memset(rdram + pCol, 0, 0x60u);
            std::memset(rdram + sp, 0, 0x20u);
            const bool got = (lcsCallGuest(rdram, ctx, runtime, 0x001921A0u, sp, {pP, pCol, pEnt, 1u, 0u, 0u, 1u, 0u},
                                           zGuess - 40.0f) &
                              0xFFu) != 0u;
            if (!got)
                return false;
            std::memcpy(&z, rdram + pCol + 8u, 4);
            std::memcpy(surf, rdram + pCol + 0x30u, 4); // after point (+0) and normal (+0x20)
            return std::isfinite(z);
        }
        const float a[3] = {x, y, zGuess + 40.0f}, b[3] = {x + 0.3f, y + 0.3f, zGuess - 40.0f}; // not exactly vertical
        float hit[3];
        if (!gpsBlocked(rdram, ctx, runtime, sp, a, b, hit))
            return false;
        z = hit[2];
        std::memcpy(surf, rdram + sp + 0x120u + 0x20u, 4);
        return true;
    }

    // Off the road (a mission starting or ending in a car park, a yard, a
    // base): the game's road nodes do not go there, and its pedestrian nodes
    // do not join the roads (VCS: no link between the two sets). So a path
    // from `from` over a grid of 8-unit cells to the cheapest of `goals`
    // (its index in `reached`). VCS: each cell's ground from the game's
    // vertical line test (gpsGround): a roof blocks it, grass costs 8 times
    // pavement (the first mission's base: lanes, not the lawns). LCS: steps
    // in line of sight 1.5 units above the ground. Then shortened where a
    // straight run stays in sight on pavement. One goal: the box around both
    // ends (A*); several (the road nodes around the player): 240 units around
    // `from` (Dijkstra). Empty when there is none or the budget runs out.
    std::vector<std::array<float, 3>> gpsGridPath(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sp,
                                                  const float from[3], const std::vector<std::array<float, 3>> &goals,
                                                  int &reached)
    {
        static const bool s_log = std::getenv("PS2X_GPS_LOG") != nullptr;
        constexpr float kCell = 8.0f, kMargin = 40.0f, kEye = 1.5f, kAround = 240.0f;
        reached = -1;
        std::vector<std::array<float, 3>> path;
        if (goals.empty())
            return path;
        const bool single = goals.size() == 1u;
        float minX = from[0] - kAround, minY = from[1] - kAround, maxX = from[0] + kAround, maxY = from[1] + kAround;
        if (single)
        {
            minX = std::min(from[0], goals[0][0]) - kMargin;
            minY = std::min(from[1], goals[0][1]) - kMargin;
            maxX = std::max(from[0], goals[0][0]) + kMargin;
            maxY = std::max(from[1], goals[0][1]) + kMargin;
        }
        const int w = std::min(64, static_cast<int>((maxX - minX) / kCell) + 1);
        const int h = std::min(64, static_cast<int>((maxY - minY) / kCell) + 1);
        const auto inside = [&](const float p[3])
        { return p[0] >= minX && p[1] >= minY && p[0] <= minX + (w - 1) * kCell && p[1] <= minY + (h - 1) * kCell; };
        const auto cellOf = [&](const float p[3])
        {
            const int cx = std::clamp(static_cast<int>((p[0] - minX) / kCell + 0.5f), 0, w - 1);
            const int cy = std::clamp(static_cast<int>((p[1] - minY) / kCell + 0.5f), 0, h - 1);
            return cy * w + cx;
        };
        const int n = w * h;
        const int startCell = cellOf(from);
        std::vector<int> goalAt(static_cast<size_t>(n), -1); // cell -> goal index
        for (size_t k = 0; k < goals.size(); ++k)
            if (single || inside(goals[k].data()))
            {
                int &slot = goalAt[static_cast<size_t>(cellOf(goals[k].data()))];
                if (slot < 0)
                    slot = static_cast<int>(k);
            }
        // Heights: the higher end for the roof test (node heights are coarse:
        // whole units; the road by the base read 6 with the ground at 13).
        const float top = single ? std::max(from[2], goals[0][2]) : from[2];
        const auto point = [&](int c, float out[3])
        {
            if (c == startCell)
                std::copy(from, from + 3, out);
            else if (goalAt[static_cast<size_t>(c)] >= 0)
                std::copy(goals[static_cast<size_t>(goalAt[static_cast<size_t>(c)])].begin(),
                          goals[static_cast<size_t>(goalAt[static_cast<size_t>(c)])].end(), out);
            else
            {
                out[0] = minX + static_cast<float>(c % w) * kCell;
                out[1] = minY + static_cast<float>(c / w) * kCell;
                out[2] = top;
            }
        };
        int checks = 0;
        // Each cell's ground, once: 0 unknown, 1 open (paved), 2 grass (VCS
        // surface 2), 3 blocked (a roof: the hit over 4 units above `top`, or
        // nothing hit). LCS: open.
        std::vector<uint8_t> ground(static_cast<size_t>(n), 0);
        const auto cellKind = [&](int c) -> uint8_t
        {
            uint8_t &k = ground[static_cast<size_t>(c)];
            if (k != 0u)
                return k;
            if (c == startCell || goalAt[static_cast<size_t>(c)] >= 0 || !g_gps->vcs)
                return k = 1;
            float p[3], z = 0.0f;
            uint8_t sf[4] = {};
            point(c, p);
            ++checks;
            if (!gpsGround(rdram, ctx, runtime, sp, p[0], p[1], top, z, sf) || z > top + 4.0f)
                return k = 3;
            return k = sf[2] == 2u ? 2 : 1;
        };
        const auto clear = [&](int a, int b)
        {
            float pa[3], pb[3], hit[3];
            point(a, pa);
            point(b, pb);
            pa[2] += kEye;
            pb[2] += kEye;
            ++checks;
            return !gpsBlocked(rdram, ctx, runtime, sp, pa, pb, hit);
        };
        // A straight run a..b for the shortening: over no blocked cell nor
        // grass (sampled every half cell), and in sight.
        const auto straight = [&](int a, int b)
        {
            float pa[3], pb[3];
            point(a, pa);
            point(b, pb);
            const int steps = std::max(1, static_cast<int>(std::hypot(pb[0] - pa[0], pb[1] - pa[1]) / (kCell * 0.5f)));
            for (int k = 1; k < steps; ++k)
            {
                const float t = static_cast<float>(k) / static_cast<float>(steps);
                const float q[3] = {pa[0] + (pb[0] - pa[0]) * t, pa[1] + (pb[1] - pa[1]) * t, 0.0f};
                if (cellKind(cellOf(q)) != 1u)
                    return false;
            }
            return clear(a, b);
        };
        std::vector<float> cost(static_cast<size_t>(n), 1e30f);
        std::vector<int> parent(static_cast<size_t>(n), -1);
        std::vector<uint8_t> closed(static_cast<size_t>(n), 0);
        const auto heuristic = [&](int c)
        {
            if (!single)
                return 0.0f;
            float p[3];
            point(c, p);
            return std::hypot(p[0] - goals[0][0], p[1] - goals[0][1]);
        };
        using Entry = std::pair<float, int>;
        std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> open;
        cost[static_cast<size_t>(startCell)] = 0.0f;
        open.push({heuristic(startCell), startCell});
        int goalCell = -1;
        while (!open.empty() && checks < 6000)
        {
            const int c = open.top().second;
            open.pop();
            if (closed[static_cast<size_t>(c)])
                continue;
            closed[static_cast<size_t>(c)] = 1;
            if (goalAt[static_cast<size_t>(c)] >= 0)
            {
                goalCell = c;
                break;
            }
            const int cx = c % w, cy = c / w;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                {
                    const int nx = cx + dx, ny = cy + dy;
                    if ((dx == 0 && dy == 0) || nx < 0 || ny < 0 || nx >= w || ny >= h)
                        continue;
                    const int m = ny * w + nx;
                    if (closed[static_cast<size_t>(m)])
                        continue;
                    const uint8_t kind = cellKind(m);
                    if (kind == 3u)
                        continue;
                    float p[3], q[3];
                    point(c, p);
                    point(m, q);
                    const float cm = cost[static_cast<size_t>(c)] +
                                     std::hypot(q[0] - p[0], q[1] - p[1]) * (kind == 2u ? 8.0f : 1.0f);
                    // VCS: the ground test has found the buildings already.
                    if (cm >= cost[static_cast<size_t>(m)] || (!g_gps->vcs && !clear(c, m)))
                        continue;
                    cost[static_cast<size_t>(m)] = cm;
                    parent[static_cast<size_t>(m)] = c;
                    open.push({cm + heuristic(m), m});
                }
        }
        if (goalCell < 0)
        {
            if (s_log)
                std::cerr << "[gps] grid path: none (" << checks << " checks, " << w << "x" << h << ", " << goals.size()
                          << " goals)" << std::endl;
            return path;
        }
        reached = goalAt[static_cast<size_t>(goalCell)];
        std::vector<int> cells;
        for (int c = goalCell; c >= 0; c = parent[static_cast<size_t>(c)])
            cells.push_back(c);
        std::reverse(cells.begin(), cells.end());
        // Shorten: from each kept cell, jump to the farthest straight run.
        for (size_t i = 0; i < cells.size();)
        {
            float p[3];
            point(cells[i], p);
            path.push_back({p[0], p[1], p[2]});
            if (i + 1u >= cells.size())
                break;
            size_t j = cells.size() - 1u;
            while (j > i + 1u && !straight(cells[i], cells[j]))
                --j;
            i = j;
        }
        if (s_log)
            std::cerr << "[gps] grid path: " << path.size() << " points, " << checks << " checks, " << w << "x" << h
                      << ", goal " << reached << " of " << goals.size() << ", cost " << cost[static_cast<size_t>(goalCell)]
                      << std::endl;
        return path;
    }

    // Hand-drawn lanes where the game's roads do not lead the right way.
    // VCS Fort Baxter (the first mission starts there): the game's own road
    // nodes in the base link straight across the lawns, and the base is left
    // by its west gate lane and entered by the east one (one way each). The
    // lanes were recorded by driving them (PS2X_GPS_RECORD).
    namespace gps_baxter
    {
        // Generated from the owner's recorded drive (PS2X_GPS_RECORD), 2026-11-26.
        constexpr float kBaxterNodes[][3] = {
            {-1629.8f, -138.8f, 14.1f},
            {-1635.5f, -140.6f, 14.3f},
            {-1641.6f, -140.9f, 14.1f},
            {-1647.7f, -140.5f, 14.1f},
            {-1653.9f, -140.1f, 14.1f},
            {-1660.1f, -139.7f, 14.1f},
            {-1662.8f, -134.3f, 14.1f},
            {-1663.0f, -128.2f, 14.1f},
            {-1664.4f, -122.2f, 14.1f},
            {-1670.3f, -120.5f, 14.1f},
            {-1676.5f, -119.8f, 14.1f},
            {-1682.7f, -119.2f, 14.1f},
            {-1689.0f, -118.9f, 14.1f},
            {-1695.2f, -119.4f, 14.1f},
            {-1701.2f, -120.2f, 14.1f},
            {-1707.2f, -120.9f, 14.1f},
            {-1713.2f, -122.2f, 14.1f},
            {-1715.0f, -128.0f, 14.1f},
            {-1715.3f, -134.1f, 14.1f},
            {-1715.5f, -140.2f, 14.1f},
            {-1715.7f, -146.5f, 14.1f},
            {-1715.8f, -152.5f, 14.1f},
            {-1715.8f, -158.7f, 14.1f},
            {-1715.9f, -164.9f, 14.1f},
            {-1716.0f, -171.0f, 14.1f},
            {-1716.0f, -177.0f, 14.1f},
            {-1712.9f, -182.2f, 14.1f},
            {-1707.0f, -183.9f, 14.1f},
            {-1700.8f, -184.3f, 14.1f},
            {-1694.8f, -184.5f, 14.1f},
            {-1688.8f, -184.7f, 14.1f},
            {-1682.7f, -184.8f, 14.1f},
            {-1676.6f, -184.6f, 14.1f},
            {-1672.1f, -180.5f, 14.1f},
            {-1670.3f, -174.6f, 14.1f},
            {-1670.7f, -168.6f, 14.1f},
            {-1670.9f, -162.4f, 14.1f},
            {-1670.5f, -156.2f, 14.1f},
            {-1670.2f, -149.8f, 14.1f},
            {-1670.0f, -143.6f, 14.1f},
            {-1669.7f, -137.3f, 14.1f},
            {-1670.1f, -131.2f, 14.1f},
            {-1674.2f, -126.7f, 14.1f},
            {-1680.3f, -125.2f, 14.1f},
            {-1686.4f, -125.1f, 14.1f},
            {-1692.5f, -126.2f, 14.1f},
            {-1698.7f, -126.7f, 14.1f},
            {-1704.9f, -127.3f, 14.1f},
            {-1720.3f, -180.5f, 14.1f},
            {-1720.3f, -186.5f, 14.1f},
            {-1720.2f, -192.6f, 14.1f},
            {-1720.7f, -199.0f, 14.1f},
            {-1721.4f, -205.1f, 14.1f},
            {-1725.0f, -209.9f, 14.1f},
            {-1727.0f, -215.7f, 14.1f},
            {-1727.8f, -221.9f, 14.1f},
            {-1728.2f, -228.0f, 14.1f},
            {-1728.3f, -234.1f, 14.1f},
            {-1728.4f, -240.3f, 14.1f},
            {-1728.4f, -246.6f, 14.2f},
            {-1728.1f, -252.7f, 14.2f},
            {-1727.8f, -258.7f, 14.3f},
            {-1727.5f, -265.1f, 14.3f},
            {-1727.4f, -271.2f, 14.1f},
            {-1727.4f, -277.3f, 14.1f},
            {-1727.4f, -283.5f, 14.1f},
            {-1727.4f, -289.5f, 14.2f},
            {-1727.4f, -295.6f, 14.2f},
            {-1727.3f, -301.7f, 14.1f},
            {-1723.2f, -306.3f, 14.2f},
            {-1717.9f, -309.2f, 14.2f},
            {-1715.2f, -303.7f, 14.2f},
            {-1715.5f, -297.6f, 14.1f},
            {-1715.0f, -291.3f, 14.2f},
            {-1715.2f, -285.3f, 14.1f},
            {-1715.0f, -279.1f, 14.1f},
            {-1714.8f, -273.1f, 14.1f},
            {-1714.5f, -267.0f, 14.2f},
            {-1718.9f, -262.6f, 14.3f},
            {-1720.4f, -215.9f, 14.1f},
            {-1709.5f, -190.8f, 14.1f},
            {-1703.2f, -190.7f, 14.1f},
            {-1696.8f, -190.1f, 14.1f},
            {-1690.5f, -189.5f, 14.1f},
            {-1672.2f, -188.1f, 14.1f},
            {-1670.7f, -194.1f, 14.1f},
            {-1671.5f, -200.1f, 14.1f},
            {-1672.1f, -206.2f, 14.1f},
            {-1671.8f, -212.3f, 14.1f},
            {-1671.5f, -218.4f, 14.1f},
            {-1671.2f, -224.5f, 14.1f},
            {-1671.1f, -230.6f, 14.1f},
            {-1671.0f, -236.7f, 14.1f},
            {-1670.9f, -242.8f, 14.1f},
            {-1670.8f, -249.0f, 14.1f},
            {-1670.8f, -255.1f, 14.1f},
            {-1665.9f, -258.8f, 14.2f},
            {-1659.7f, -258.9f, 14.2f},
            {-1653.7f, -258.5f, 14.1f},
            {-1647.5f, -258.3f, 14.1f},
            {-1641.2f, -258.1f, 14.1f},
            {-1635.0f, -258.0f, 14.1f},
            {-1628.7f, -258.0f, 14.1f},
            {-1622.7f, -258.0f, 14.1f},
            {-1616.4f, -258.0f, 14.1f},
            {-1610.4f, -258.0f, 14.1f},
            {-1604.1f, -258.0f, 14.1f},
            {-1598.0f, -257.1f, 14.1f},
            {-1595.1f, -251.7f, 14.2f},
            {-1595.1f, -245.5f, 14.2f},
            {-1594.8f, -239.1f, 14.2f},
            {-1594.6f, -232.9f, 14.2f},
            {-1594.3f, -226.8f, 14.2f},
            {-1594.0f, -220.7f, 14.2f},
            {-1593.7f, -214.3f, 14.2f},
            {-1593.5f, -208.1f, 14.2f},
            {-1593.2f, -202.1f, 14.2f},
            {-1593.1f, -196.0f, 14.2f},
            {-1593.2f, -190.0f, 14.2f},
            {-1593.3f, -183.9f, 14.1f},
            {-1593.2f, -177.9f, 14.1f},
            {-1593.3f, -171.8f, 14.1f},
            {-1593.4f, -165.7f, 14.1f},
            {-1593.4f, -159.5f, 14.1f},
            {-1593.5f, -153.4f, 14.1f},
            {-1593.5f, -147.4f, 14.1f},
            {-1593.7f, -141.2f, 14.2f},
            {-1599.4f, -139.2f, 14.2f},
            {-1605.5f, -139.4f, 14.1f},
            {-1611.5f, -139.7f, 14.1f},
            {-1617.7f, -139.5f, 14.1f},
            {-1623.7f, -139.3f, 14.1f},
            {-1677.7f, -255.3f, 14.1f},
            {-1683.5f, -256.6f, 14.2f},
            {-1689.7f, -256.8f, 14.2f},
            {-1695.8f, -256.6f, 14.2f},
            {-1701.9f, -256.6f, 14.2f},
            {-1708.0f, -256.8f, 14.2f},
            {-1714.3f, -257.2f, 14.2f},
            {-1720.3f, -257.7f, 14.2f},
        };
        // a, b, one-way (a -> b only)
        constexpr int16_t kBaxterLinks[][3] = {
            {0, 1, 0},
            {1, 2, 0},
            {2, 3, 0},
            {3, 4, 0},
            {4, 5, 0},
            {5, 6, 0},
            {6, 7, 0},
            {7, 8, 0},
            {8, 9, 0},
            {9, 10, 0},
            {10, 11, 0},
            {11, 12, 0},
            {12, 13, 0},
            {13, 14, 0},
            {14, 15, 0},
            {15, 16, 0},
            {16, 17, 0},
            {17, 18, 0},
            {18, 19, 0},
            {19, 20, 0},
            {20, 21, 0},
            {21, 22, 0},
            {22, 23, 0},
            {23, 24, 0},
            {24, 25, 0},
            {25, 26, 0},
            {26, 27, 0},
            {27, 28, 0},
            {28, 29, 0},
            {29, 30, 0},
            {30, 31, 0},
            {31, 32, 0},
            {32, 33, 0},
            {33, 34, 0},
            {34, 35, 0},
            {35, 36, 0},
            {36, 37, 0},
            {37, 38, 0},
            {38, 39, 0},
            {39, 40, 0},
            {40, 41, 0},
            {41, 42, 0},
            {42, 43, 0},
            {43, 44, 0},
            {44, 45, 0},
            {45, 46, 0},
            {46, 47, 0},
            {17, 47, 0},
            {24, 48, 0},
            {48, 49, 0},
            {49, 50, 0},
            {50, 51, 0},
            {51, 52, 0},
            {52, 53, 0},
            {53, 54, 0},
            {54, 55, 0},
            {55, 56, 0},
            {56, 57, 0},
            {57, 58, 0},
            {58, 59, 0},
            {59, 60, 0},
            {60, 61, 0},
            {61, 62, 0},
            {62, 63, 1},
            {63, 64, 1},
            {64, 65, 1},
            {65, 66, 1},
            {66, 67, 1},
            {67, 68, 1},
            {68, 69, 1},
            {70, 71, 1},
            {71, 72, 1},
            {72, 73, 1},
            {73, 74, 1},
            {74, 75, 1},
            {75, 76, 1},
            {76, 77, 1},
            {77, 78, 1},
            {61, 78, 0},
            {55, 79, 0},
            {52, 79, 0},
            {50, 80, 0},
            {80, 81, 0},
            {81, 82, 0},
            {82, 83, 0},
            {31, 83, 0},
            {32, 84, 0},
            {84, 85, 0},
            {85, 86, 0},
            {86, 87, 0},
            {87, 88, 0},
            {88, 89, 0},
            {89, 90, 0},
            {90, 91, 0},
            {91, 92, 0},
            {92, 93, 0},
            {93, 94, 0},
            {94, 95, 0},
            {95, 96, 0},
            {96, 97, 0},
            {97, 98, 0},
            {98, 99, 0},
            {99, 100, 0},
            {100, 101, 0},
            {101, 102, 0},
            {102, 103, 0},
            {103, 104, 0},
            {104, 105, 0},
            {105, 106, 0},
            {106, 107, 0},
            {107, 108, 0},
            {108, 109, 0},
            {109, 110, 0},
            {110, 111, 0},
            {111, 112, 0},
            {112, 113, 0},
            {113, 114, 0},
            {114, 115, 0},
            {115, 116, 0},
            {116, 117, 0},
            {117, 118, 0},
            {118, 119, 0},
            {119, 120, 0},
            {120, 121, 0},
            {121, 122, 0},
            {122, 123, 0},
            {123, 124, 0},
            {124, 125, 0},
            {125, 126, 0},
            {126, 127, 0},
            {127, 128, 0},
            {128, 129, 0},
            {129, 130, 0},
            {130, 131, 0},
            {0, 131, 0},
            {5, 39, 0},
            {33, 84, 0},
            {94, 132, 0},
            {132, 133, 0},
            {133, 134, 0},
            {134, 135, 0},
            {135, 136, 0},
            {136, 137, 0},
            {137, 138, 0},
            {138, 139, 0},
            {61, 139, 0},
        };
        constexpr int kBaxterExit = 69, kBaxterEntrance = 70;

        constexpr float kMinX = -1740.0f, kMaxX = -1580.0f, kMinY = -312.0f, kMaxY = -105.0f;
    }
    bool gpsInBaxter(const float p[3])
    {
        return g_gps->vcs && p[0] > gps_baxter::kMinX && p[0] < gps_baxter::kMaxX && p[1] > gps_baxter::kMinY &&
               p[1] < gps_baxter::kMaxY;
    }
    // The lane path from the lane point nearest `from` to lane point `to`
    // (Dijkstra over the hand-drawn lanes, one-way links respected).
    std::vector<std::array<float, 3>> gpsBaxterPath(const float from[3], int to)
    {
        using namespace gps_baxter;
        constexpr int n = static_cast<int>(sizeof(kBaxterNodes) / sizeof(kBaxterNodes[0]));
        int start = 0;
        float best = 1e30f;
        for (int k = 0; k < n; ++k)
        {
            const float d = std::hypot(kBaxterNodes[k][0] - from[0], kBaxterNodes[k][1] - from[1]);
            if (d < best)
            {
                best = d;
                start = k;
            }
        }
        std::vector<float> cost(n, 1e30f);
        std::vector<int> parent(n, -1);
        using Entry = std::pair<float, int>;
        std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> open;
        cost[static_cast<size_t>(start)] = 0.0f;
        open.push({0.0f, start});
        while (!open.empty())
        {
            const auto [c, a] = open.top();
            open.pop();
            if (a == to)
                break;
            if (c > cost[static_cast<size_t>(a)])
                continue;
            for (const auto &l : kBaxterLinks)
            {
                int b = -1;
                if (l[0] == a)
                    b = l[1];
                else if (l[1] == a && l[2] == 0)
                    b = l[0];
                if (b < 0)
                    continue;
                const float cb = c + std::hypot(kBaxterNodes[b][0] - kBaxterNodes[a][0], kBaxterNodes[b][1] - kBaxterNodes[a][1]);
                if (cb < cost[static_cast<size_t>(b)])
                {
                    cost[static_cast<size_t>(b)] = cb;
                    parent[static_cast<size_t>(b)] = a;
                    open.push({cb, b});
                }
            }
        }
        std::vector<std::array<float, 3>> path;
        if (parent[static_cast<size_t>(to)] < 0 && to != start)
            return path;
        for (int k = to; k >= 0; k = parent[static_cast<size_t>(k)])
            path.push_back({kBaxterNodes[k][0], kBaxterNodes[k][1], kBaxterNodes[k][2]});
        std::reverse(path.begin(), path.end());
        return path;
    }
    int gpsBaxterNearest(const float p[3])
    {
        using namespace gps_baxter;
        int best = 0;
        float bestD = 1e30f;
        for (int k = 0; k < static_cast<int>(sizeof(kBaxterNodes) / sizeof(kBaxterNodes[0])); ++k)
        {
            const float d = std::hypot(kBaxterNodes[k][0] - p[0], kBaxterNodes[k][1] - p[1]);
            if (d < bestD)
            {
                bestD = d;
                best = k;
            }
        }
        return best;
    }
    // From lane point `from` to the lane point nearest `to`: the reverse
    // problem (into the base), by searching from each candidate end.
    std::vector<std::array<float, 3>> gpsBaxterPathTo(int from, const float to[3])
    {
        using namespace gps_baxter;
        const float at[3] = {kBaxterNodes[from][0], kBaxterNodes[from][1], kBaxterNodes[from][2]};
        return gpsBaxterPath(at, gpsBaxterNearest(to));
    }
    // The car node nearest a point (for joining the lanes to the roads).
    int32_t gpsNearestCarNode(const uint8_t *rdram, const float p[3])
    {
        uint32_t paths = 0, nodes = 0, numCar = 0;
        std::memcpy(&paths, rdram + g_gps->pathsPtr, 4);
        if (paths == 0u || paths >= PS2_RAM_SIZE - 0x8000u)
            return -1;
        std::memcpy(&nodes, rdram + paths, 4);
        std::memcpy(&numCar, rdram + paths + g_gps->carCountOff, 4);
        if (nodes == 0u || nodes + 0x4000u * g_gps->nodeSize > PS2_RAM_SIZE)
            return -1;
        int32_t best = -1;
        float bestD = 1e30f;
        for (uint32_t k = 0; k < std::min<uint32_t>(numCar, 0x4000u); ++k)
        {
            float q[3];
            gpsNodePos(rdram, nodes, static_cast<int32_t>(k), q);
            const float d = std::hypot(q[0] - p[0], q[1] - p[1]);
            if (d < bestD)
            {
                bestD = d;
                best = static_cast<int32_t>(k);
            }
        }
        return best;
    }

    // Searches a route from `startPos` to g.target into g.route; keeps the
    // previous route when the search fails (no flicker on a bad frame).
    struct LcsGps;
    void lcsGpsSearch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sp, const float startPos[3], LcsGps &g)
    {
        static const bool s_log = std::getenv("PS2X_GPS_LOG") != nullptr;
        uint32_t paths = 0;
        std::memcpy(&paths, rdram + g_gps->pathsPtr, 4);
        if (paths == 0u || paths >= PS2_RAM_SIZE)
            return;
        float start[4] = {startPos[0], startPos[1], startPos[2], 0.0f};
        // Scratch for the nearest-node lookups (above sp).
        const uint32_t pStart = sp + 0x40u, pTarget = sp + 0x50u;
        const float target[4] = {g.target[0], g.target[1], g.target[2], 0.0f};
        std::memcpy(rdram + pStart, start, 16);
        std::memcpy(rdram + pTarget, target, 16);
        // The end nodes: the game's nearest car node (LCS 0x149A28: paths,
        // &pos, type 0 = cars, four filter flags, $f12 = search radius). VCS:
        // the nearest car node is found here (below), as the end node is.
        int32_t startNode = 0, targetNode = 0;
        if (!g_gps->vcs)
        {
            startNode = static_cast<int32_t>(
                lcsCallGuest(rdram, ctx, runtime, 0x00149A28u, sp, {paths, pStart, 0u, 0u, 0u, 0u, 0u}, 200.0f));
            targetNode = static_cast<int32_t>(
                lcsCallGuest(rdram, ctx, runtime, 0x00149A28u, sp, {paths, pTarget, 0u, 0u, 0u, 0u, 0u}, 400.0f));
        }
        if (startNode < 0 || targetNode < 0)
        {
            if (s_log)
                std::cerr << "[gps] no road node near " << (startNode < 0 ? "the player" : "the target") << std::endl;
            return;
        }
        // The route itself: A* over the game's node graph, read only (the
        // game's own search keeps its distances in the nodes and is reset
        // elsewhere, so calling it from here fails). Nodes: array at
        // paths+0, 0x14 bytes, position int16 x/y/z at +4 (1/8 units), first
        // link int16 at +0xC, link count in the low nibble of +0x10. Links:
        // u16 node index (low 14 bits) at paths+8.
        uint32_t nodes = 0, links = 0;
        std::memcpy(&nodes, rdram + paths, 4);
        std::memcpy(&links, rdram + paths + g_gps->linksOff, 4);
        constexpr int32_t kMaxNodes = 0x4000;
        if (startNode >= kMaxNodes || targetNode >= kMaxNodes)
            return; // not a node index (seen once: a stale lookup result)
        if (nodes == 0u || links == 0u || nodes + kMaxNodes * g_gps->nodeSize > PS2_RAM_SIZE || links >= PS2_RAM_SIZE)
            return;
        const auto pos = [&](int32_t n, float out[3]) { gpsNodePos(rdram, nodes, n, out); };
        if (g_gps->vcs)
        {
            // Nearest car node to the player (a height difference over 8
            // units costs extra, as for the end node).
            uint32_t numCar = 0;
            std::memcpy(&numCar, rdram + paths + g_gps->carCountOff, 4);
            numCar = std::min<uint32_t>(numCar, kMaxNodes);
            float best = 1e30f;
            startNode = -1;
            for (uint32_t n = 0; n < numCar; ++n)
            {
                float q[3];
                pos(static_cast<int32_t>(n), q);
                const float d = std::hypot(q[0] - start[0], q[1] - start[1]) +
                                3.0f * std::max(0.0f, std::fabs(q[2] - start[2]) - 8.0f);
                if (d < best)
                {
                    best = d;
                    startNode = static_cast<int32_t>(n);
                }
            }
            if (g.startOverride >= 0 && g.startOverride < static_cast<int32_t>(numCar))
            {
                startNode = g.startOverride;
                best = 0.0f;
            }
            if (startNode < 0 || best > 200.0f)
            {
                if (s_log)
                    std::cerr << "[gps] no road node near the player" << std::endl;
                return;
            }
        }
        // Off the road, the route starts where the approach meets it.
        if (g.startOverride >= 0 && g.startOverride < kMaxNodes)
            startNode = g.startOverride;
        // The end node: the nearest car node that can see the marker (the
        // game's CWorld::ProcessLineOfSight 0x174538, buildings only), else
        // the nearest. Nearest alone picks streets behind the marker's
        // building (the first safehouse alley). Collision is streamed, so
        // far away the test passes everywhere; the search repeats and the
        // end corrects itself on approach. Car nodes: the first u32 count
        // at paths+0x18; a height difference over 8 units costs extra.
        {
            uint32_t numCar = 0;
            std::memcpy(&numCar, rdram + paths + g_gps->carCountOff, 4);
            numCar = std::min<uint32_t>(numCar, kMaxNodes);
            std::vector<std::pair<float, int32_t>> near;
            for (uint32_t n = 0; n < numCar; ++n)
            {
                float q[3];
                pos(static_cast<int32_t>(n), q);
                // VCS: a tunnel under a marker is only a few units lower
                // (the first mission's, at the airport), so height counts
                // from 3 units, and more.
                const float dz = std::fabs(q[2] - target[2]);
                const float d = std::hypot(q[0] - target[0], q[1] - target[1]) +
                                (g_gps->vcs ? 10.0f * std::max(0.0f, dz - 3.0f) : 3.0f * std::max(0.0f, dz - 8.0f));
                near.push_back({d, static_cast<int32_t>(n)});
            }
            std::sort(near.begin(), near.end());
            if (!near.empty())
                targetNode = near[0].second;
            const bool sameMarker = std::hypot(g.endFor[0] - target[0], g.endFor[1] - target[1]) < 5.0f;
            if (!sameMarker)
                g.endNode = -1;
            // Collision around the marker is only loaded when close.
            const bool close = std::hypot(start[0] - target[0], start[1] - target[1]) < 150.0f;
            if (sameMarker && g.endNode >= 0)
            {
                targetNode = g.endNode;
                near.clear(); // locked: no more tests
            }
            else if (!close)
                near.clear(); // too far to test: nearest for now
            const uint32_t pA = sp + 0x100u, pB = sp + 0x110u, pCol = sp + 0x120u, pEnt = sp + 0x180u;
            for (size_t c = 0; c < near.size() && c < 12u && near[c].first < 120.0f; ++c)
            {
                float a[4], b[4] = {target[0], target[1], target[2] + 1.5f, 0.0f};
                pos(near[c].second, a);
                a[2] += 1.5f;
                a[3] = 0.0f;
                std::memcpy(rdram + pA, a, 16);
                std::memcpy(rdram + pB, b, 16);
                std::memset(rdram + pCol, 0, 0x60u);
                std::memset(rdram + sp, 0, 0x20u);
                const uint32_t one = 1u;
                std::memcpy(rdram + sp + 0x08u, &one, 4); // ignoreSeeThrough
                std::memcpy(rdram + sp + 0x10u, &one, 4); // ignoreSomeObjects
                // CWorld::ProcessLineOfSight, buildings only: LCS 0x174538;
                // VCS 0x1908C0, the original under the free-aim hook.
                bool blocked = false;
                if (!g_gps->vcs)
                    blocked = (lcsCallGuest(rdram, ctx, runtime, 0x00174538u, sp, {pA, pB, pCol, pEnt, 1u, 0u, 0u, 0u}) &
                               0xFFu) != 0u;
                else if (g_vcsOrigLineOfSight)
                {
                    const R5900Context saved = *ctx;
                    SET_GPR_U32(ctx, 29, sp);
                    SET_GPR_U32(ctx, 4, pA);
                    SET_GPR_U32(ctx, 5, pB);
                    SET_GPR_U32(ctx, 6, pCol);
                    SET_GPR_U32(ctx, 7, pEnt);
                    SET_GPR_U32(ctx, 8, 1u);
                    SET_GPR_U32(ctx, 9, 0u);
                    SET_GPR_U32(ctx, 10, 0u);
                    SET_GPR_U32(ctx, 11, 0u);
                    g_vcsOrigLineOfSight(rdram, ctx, runtime);
                    blocked = (getRegU32(ctx, 2) & 0xFFu) != 0u;
                    *ctx = saved;
                }
                float hit[3];
                std::memcpy(hit, rdram + pCol, 12);
                // A hit right at the marker (a door or wall it stands on) is clear.
                if (!blocked || std::hypot(hit[0] - b[0], hit[1] - b[1]) < 4.0f)
                {
                    targetNode = near[c].second;
                    g.endNode = targetNode;
                    std::copy(target, target + 3, g.endFor);
                    if (s_log)
                        std::cerr << "[gps] marker entrance locked: node " << targetNode << std::endl;
                    break;
                }
            }
        }
        // Into Fort Baxter (VCS): the road route ends by the entrance gate;
        // the hand-drawn lanes lead on to the marker (below).
        const bool intoBaxter = gpsInBaxter(g.target) && !gpsInBaxter(start);
        if (intoBaxter)
        {
            const auto &e = gps_baxter::kBaxterNodes[gps_baxter::kBaxterEntrance];
            const float at[3] = {e[0], e[1], e[2]};
            if (const int32_t n = gpsNearestCarNode(rdram, at); n >= 0 && n < kMaxNodes)
                targetNode = n;
        }
        float goal[3];
        pos(targetNode, goal);
        const auto heuristic = [&](int32_t n)
        {
            float p[3];
            pos(n, p);
            return std::hypot(p[0] - goal[0], p[1] - goal[1]);
        };
        std::vector<float> cost(kMaxNodes, 1e30f);
        std::vector<int32_t> from(kMaxNodes, -1);
        using Entry = std::pair<float, int32_t>;
        std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> open;
        cost[startNode] = 0.0f;
        open.push({heuristic(startNode), startNode});
        int expanded = 0;
        while (!open.empty() && expanded < 20000)
        {
            const auto [f, n] = open.top();
            open.pop();
            if (n == targetNode)
                break;
            if (f - heuristic(n) > cost[n] + 0.01f)
                continue; // stale entry
            ++expanded;
            int16_t first = 0;
            int numLinks = 0;
            gpsNodeLinks(rdram, nodes, n, first, numLinks);
            float p[3];
            pos(n, p);
            for (int l = 0; l < numLinks; ++l)
            {
                const uint32_t at = links + static_cast<uint32_t>(first + l) * 2u;
                if (first < 0 || at + 2u > PS2_RAM_SIZE)
                    break;
                uint16_t raw = 0;
                std::memcpy(&raw, rdram + at, 2);
                const int32_t m = raw & 0x3FFF;
                float q[3];
                pos(m, q);
                const float c = cost[n] + std::hypot(q[0] - p[0], q[1] - p[1]);
                if (c < cost[m])
                {
                    cost[m] = c;
                    from[m] = n;
                    open.push({c + heuristic(m), m});
                }
            }
        }
        if (from[targetNode] < 0 && targetNode != startNode)
        {
            if (s_log)
                std::cerr << "[gps] no route " << startNode << " -> " << targetNode << std::endl;
            return; // keep the previous route
        }
        const std::vector<std::array<float, 4>> old = std::move(g.route);
        g.route.clear();
        std::vector<int32_t> chain;
        for (int32_t n = targetNode; n >= 0 && chain.size() < 4000u; n = from[n])
            chain.push_back(n);
        // Lanes of the link a -> b: per-link car path link index (u16 at
        // *(paths+0x10)) into 12-byte records at *(paths+4), lanes byte +8
        // (low 3 bits one way, next 3 the other; 0 for alleys and tracks).
        uint32_t carLinks = 0, linkToCar = 0;
        std::memcpy(&carLinks, rdram + paths + 4u, 4);
        std::memcpy(&linkToCar, rdram + paths + g_gps->linkToCarOff, 4);
        const auto lanes = [&](int32_t a, int32_t b) -> float
        {
            int16_t first = 0;
            int count = 0;
            gpsNodeLinks(rdram, nodes, a, first, count);
            for (int l = 0; first >= 0 && l < count; ++l)
            {
                uint16_t raw = 0, cl = 0;
                std::memcpy(&raw, rdram + links + static_cast<uint32_t>(first + l) * 2u, 2);
                if ((raw & 0x3FFF) != b)
                    continue;
                if (carLinks == 0u || linkToCar == 0u || carLinks >= PS2_RAM_SIZE || linkToCar >= PS2_RAM_SIZE)
                    return 1.0f;
                std::memcpy(&cl, rdram + linkToCar + static_cast<uint32_t>(first + l) * 2u, 2);
                const uint8_t b8 = rdram[(carLinks + cl * g_gps->carLinkSize + g_gps->lanesByte) & (PS2_RAM_SIZE - 1u)];
                return static_cast<float>((b8 & 7) + ((b8 >> 3) & 7));
            }
            return 1.0f;
        };
        std::reverse(chain.begin(), chain.end());
        for (size_t k = 0; k < chain.size(); ++k)
        {
            float p[3];
            pos(chain[k], p);
            const float ln = k > 0 ? lanes(chain[k - 1], chain[k]) : (chain.size() > 1 ? lanes(chain[0], chain[1]) : 1.0f);
            g.route.push_back({p[0], p[1], p[2], ln});
        }
        // Finish at the marker itself when it is off the road but near: in a
        // straight line when that is clear, else by the grid path (kept per
        // marker and end node: it costs line-of-sight checks).
        if (intoBaxter)
        {
            // Lane points count as route (lanes 1), not as the off-road end:
            // the arrival test looks for the last route point before the
            // marker, and with lanes 0 it found the road outside the gate.
            for (const auto &q : gpsBaxterPathTo(gps_baxter::kBaxterEntrance, g.target))
                g.route.push_back({q[0], q[1], q[2], 1.0f});
            g.route.push_back({g.target[0], g.target[1], g.target[2], 0.0f});
        }
        else if (std::hypot(g.target[0] - goal[0], g.target[1] - goal[1]) < 120.0f)
        {
            const bool sameTail = std::hypot(g.tailFor[0] - g.target[0], g.tailFor[1] - g.target[1]) < 5.0f &&
                                  g.tailNode == targetNode;
            if (!sameTail)
            {
                // Always by the grid search: a clear line of sight alone let
                // the line cross lawns and see-through fences to the marker.
                g.tail.clear();
                int reached = -1;
                auto path = gpsGridPath(rdram, ctx, runtime, sp, goal, {{g.target[0], g.target[1], g.target[2]}}, reached);
                for (size_t k = 1; k + 1 < path.size(); ++k) // without the ends
                    g.tail.push_back(path[k]);
                if (std::getenv("PS2X_GPS_LOG"))
                {
                    std::cerr << "[gps] tail from node " << targetNode << ":";
                    for (const auto &q : path)
                        std::cerr << " (" << q[0] << "," << q[1] << ")";
                    std::cerr << std::endl;
                }
                std::copy(g.target, g.target + 3, g.tailFor);
                g.tailNode = targetNode;
            }
            for (const auto &q : g.tail)
                g.route.push_back({q[0], q[1], q[2], 0.0f});
            g.route.push_back({g.target[0], g.target[1], g.target[2], 0.0f});
        }
        // Only the part ahead changes: when the new route meets the old one
        // within its next nodes, the old route is kept up to that node, so
        // the line by the player does not jump (the start node of a search
        // can differ by a lane or a block as the car moves).
        if (g.onRoute && old.size() >= 2u && g.route.size() >= 2u)
        {
            const auto same = [](const std::array<float, 4> &a, const std::array<float, 4> &b)
            { return std::fabs(a[0] - b[0]) < 0.5f && std::fabs(a[1] - b[1]) < 0.5f; };
            bool spliced = false;
            for (size_t i = 1; i < old.size() && i < 24u && !spliced; ++i)
                for (size_t j = 0; j < g.route.size() && j < 24u; ++j)
                    if (same(old[i], g.route[j]))
                    {
                        std::vector<std::array<float, 4>> merged(old.begin(), old.begin() + static_cast<long>(i));
                        merged.insert(merged.end(), g.route.begin() + static_cast<long>(j), g.route.end());
                        g.route = std::move(merged);
                        spliced = true;
                        break;
                    }
        }
        std::copy(g.target, g.target + 3, g.routedTo);
        if (const char *dump = std::getenv("PS2X_GPS_DUMP"))
        {
            static bool s_dumped = false;
            if (!s_dumped)
                if (FILE *f = std::fopen(dump, "wb"))
                {
                    s_dumped = true;
                    std::fwrite(rdram, 1, PS2_GUEST_RAM_SIZE, f);
                    std::fclose(f);
                    std::cerr << "[gps] dumped RAM, paths 0x" << std::hex << paths << std::dec << std::endl;
                }
        }
        if (s_log)
            std::cerr << "[gps] nodes " << startNode << " -> " << targetNode << ", from " << start[0] << "," << start[1]
                      << " to " << g.target[0] << "," << g.target[1] << ": " << g.route.size() - 1u << " route nodes, "
                      << expanded << " expanded, length " << cost[targetNode] << std::endl;
    }

    // Clips the radar-space segment a->b to the ring rIn <= |p| <= rOut;
    // up to two pieces as [t0, t1] parameter intervals.
    int lcsClipRing(const float a[2], const float b[2], float rIn, float rOut, float pieces[2][2])
    {
        const float dx = b[0] - a[0], dy = b[1] - a[1];
        const float A = dx * dx + dy * dy, B = 2.0f * (a[0] * dx + a[1] * dy), C0 = a[0] * a[0] + a[1] * a[1];
        // Interval where |a + t d| <= r, intersected with [0, 1].
        const auto inside = [&](float r, float &t0, float &t1)
        {
            if (A < 1e-12f)
            {
                t0 = 0.0f;
                t1 = C0 <= r * r ? 1.0f : -1.0f;
                return t1 >= t0;
            }
            const float disc = B * B - 4.0f * A * (C0 - r * r);
            if (disc <= 0.0f)
                return false;
            const float s = std::sqrt(disc);
            t0 = std::max(0.0f, (-B - s) / (2.0f * A));
            t1 = std::min(1.0f, (-B + s) / (2.0f * A));
            return t1 > t0;
        };
        float o0, o1;
        if (!inside(rOut, o0, o1))
            return 0;
        float i0, i1;
        if (!inside(rIn, i0, i1) || i1 <= o0 || i0 >= o1)
        {
            pieces[0][0] = o0;
            pieces[0][1] = o1;
            return 1;
        }
        int n = 0;
        if (i0 > o0)
        {
            pieces[n][0] = o0;
            pieces[n++][1] = i0;
        }
        if (i1 < o1)
        {
            pieces[n][0] = i1;
            pieces[n++][1] = o1;
        }
        return n;
    }

    // The radar hook leaves this frame's line here; the HUD hook queues it.
    GpsOverlay g_gpsPending;
    bool g_gpsPendingSet = false;
    void lcsPublishGps(GpsOverlay &&o)
    {
        o.stamp = std::chrono::steady_clock::now();
        g_gpsPending = std::move(o);
        g_gpsPendingSet = true;
    }

    // The picture on screen is a few game frames older than the game state
    // (the GS work is presented later), so the host draws the line computed
    // that many HUD frames ago: it then turns with the radar instead of
    // ahead of it, and blinks with it. PS2X_GPS_DELAY overrides (frames).
    struct GpsQueued
    {
        GpsOverlay overlay;
        bool hidden = false;
    };
    std::array<GpsQueued, 8> g_gpsQueue;
    uint32_t g_gpsQueueHead = 0; // frames pushed
    int lcsGpsDelay()
    {
        static const int s_delay = std::clamp(std::getenv("PS2X_GPS_DELAY") ? std::atoi(std::getenv("PS2X_GPS_DELAY")) : 3, 0, 7);
        return s_delay;
    }

    // The radar flash (the first mission's tutorial): CHud::Draw (0x23F438,
    // at 0x241E24) skips the radar while the flashed item (int16 0x3D9C58)
    // is 8 (the radar) and bit 3 of the frame counter (0x3D9B6C) is clear.
    // The line follows the same rule, from the HUD draw hook.
    PS2Runtime::RecompiledFunction g_lcsOrigHudDraw = nullptr;
    // Two routes (mission marker, player's map target): each one's latest
    // line, and whether it produced one this frame.
    LcsGps g_lcsGpsTarget;
    GpsOverlay g_gpsRouteOut[2];
    bool g_gpsRouteFresh[2] = {};
    void gpsRoutePublish(bool marker, GpsOverlay &&o)
    {
        g_gpsRouteOut[marker ? 1 : 0] = std::move(o);
        g_gpsRouteFresh[marker ? 1 : 0] = true;
    }
    // The line colours: the settings', else the game's (mission: LCS red /
    // VCS pink; map target: the wheel's background tint - LCS olive / VCS
    // purple).
    void gpsApplyColours(GpsOverlay &o)
    {
        const PS2HostSettings &st = ps2HostSettings();
        int mission = st.gpsColour, target = st.gpsTargetColour;
        int tint = 0, accent = 0;
        const bool wheel = ps2RadioWheelDefaultColours(tint, accent);
        if (mission < 0)
            mission = wheel ? accent : (g_gps->vcs ? 0xE65A9E : 0xDB2426);
        if (target < 0)
            target = wheel ? tint : (g_gps->vcs ? 0x6E3C8C : 0x706333);
        o.color[0] = static_cast<uint8_t>(mission >> 16);
        o.color[1] = static_cast<uint8_t>(mission >> 8);
        o.color[2] = static_cast<uint8_t>(mission);
        o.color2[0] = static_cast<uint8_t>(target >> 16);
        o.color2[1] = static_cast<uint8_t>(target >> 8);
        o.color2[2] = static_cast<uint8_t>(target);
    }
    void gpsQueuePush(bool hidden);
    void lcsHudDrawGps(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // VCS: the HUD's radar section (0x321500, $a0 = the HUD object)
        // skips the radar by the same rule (at 0x321580): int16 at HUD+0x2438
        // is 8 and bit 3 of the frame counter 0x4CD124 is clear.
        int16_t item = 0;
        uint32_t counter = 0;
        if (g_gps->vcs)
        {
            const uint32_t hud = getRegU32(ctx, 4);
            if (hud != 0u && hud < PS2_RAM_SIZE - 0x2440u)
                std::memcpy(&item, rdram + hud + 0x2438u, 2);
            std::memcpy(&counter, rdram + 0x004CD124u, 4);
        }
        else
        {
            std::memcpy(&item, rdram + 0x003D9C58u, 2);
            std::memcpy(&counter, rdram + 0x003D9B6Cu, 4);
        }
        const bool hidden = item == 8 && (counter & 8u) == 0u;
        g_lcsOrigHudDraw(rdram, ctx, runtime);
        gpsQueuePush(hidden);
    }

    // Queues this frame's line, after the HUD draw. The radar pass may run before or after the HUD's, so the
    // line is taken once it is there, not cleared up front. A frame without
    // a radar pass keeps the previous line (the radar is not drawn every HUD
    // frame) for up to 8 frames, then it is dropped (counted in game frames,
    // so a stall while streaming does not blank it).
    void gpsQueuePush(bool hidden)
    {
        static uint32_t s_missed = 0;
        std::lock_guard<std::mutex> lock(g_gpsOverlayMutex);
        g_gpsHudDrawnAt = std::chrono::steady_clock::now();
        GpsQueued &next = g_gpsQueue[(g_gpsQueueHead + 1u) % g_gpsQueue.size()];
        if (g_gpsPendingSet)
        {
            next.overlay = std::move(g_gpsPending);
            g_gpsPendingSet = false;
            s_missed = 0;
        }
        else if (++s_missed > 8u)
            next.overlay = GpsOverlay{};
        else
            next.overlay = g_gpsQueue[g_gpsQueueHead % g_gpsQueue.size()].overlay;
        next.hidden = hidden;
        ++g_gpsQueueHead;
        g_gpsOverlay = g_gpsQueue[(g_gpsQueueHead - static_cast<uint32_t>(lcsGpsDelay())) % g_gpsQueue.size()].overlay;
        g_gpsOverlayHidden = g_gpsQueue[(g_gpsQueueHead - static_cast<uint32_t>(lcsGpsDelay())) % g_gpsQueue.size()].hidden;
    }

    // One route, run after the radar draw: `marker` false = the mission
    // marker (sprite 0 blips), true = the player's own map target (the
    // coordinate blip with sprite 0x31). Its line goes to g_gpsRouteOut.
    void lcsGpsRoute(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, LcsGps &g, bool marker, uint32_t radarObj)
    {
        g_gpsRouteMarker = marker;
        if (!g.parsed)
        {
            g.parsed = true;
            if (const char *env = std::getenv("PS2X_GPS_TARGET"))
            {
                std::string s(env);
                g.relative = s.rfind("rel:", 0) == 0;
                if (g.relative)
                    s = s.substr(4);
                g.envTarget = std::sscanf(s.c_str(), "%f,%f,%f", &g.envPos[0], &g.envPos[1], &g.envPos[2]) >= 2;
            }
        }
        if (!g.envTarget && !ps2HostSettings().gpsRoute)
        {
            if (!g.route.empty())
            {
                g.route.clear();
                gpsRoutePublish(marker, GpsOverlay{});
            }
            return;
        }
        // Only the HUD radar: not the pause map (0x634760 set while it draws).
        // VCS: $ra is not the call site in the recompiled code, so the pause
        // map is told apart by the pause-menu flag.
        if (g_gps->vcs ? (vcsPauseMenuOpen(rdram) || radarObj == 0u || radarObj >= PS2_RAM_SIZE - 0x2000u)
                       : rdram[0x00634760u] != 0u)
            return;
        const R5900Context saved = *ctx;
        const uint32_t sp = (getRegU32(ctx, 29) - 0x400u) & ~0xFu;
        ++g.frames;
        // PS2X_GPS_BLIPS=1 (research, LCS): every 120 frames, each radar blip
        // in use: index, type, display, sprite, hidden, position (coordinate
        // blips) - to tell the player's own map marker from mission ones.
        if (static const bool s_blips = std::getenv("PS2X_GPS_BLIPS") != nullptr; s_blips && !g_gps->vcs && g.frames % 120u == 0u)
        {
            std::ostringstream line;
            line << "[gps] blips:";
            for (int i = 0; i < 75; ++i)
            {
                const uint8_t *e = rdram + 0x003F6360u + static_cast<uint32_t>(i) * 0x50u;
                if (e[0x33] == 0u)
                    continue;
                int16_t display = 0, sprite = 0;
                uint32_t type = 0;
                float pos[3];
                std::memcpy(&display, e + 0x3E, 2);
                std::memcpy(&sprite, e + 0x40, 2);
                std::memcpy(&type, e + 4, 4);
                std::memcpy(pos, e + 0xC, 12);
                line << " #" << i << " t" << type << " d" << display << " s" << sprite << " h" << int(e[0x42]) << " ("
                     << static_cast<int>(pos[0]) << "," << static_cast<int>(pos[1]) << ")";
            }
            std::cerr << line.str() << std::endl;
        }
        // Driving only (LCS 0x107278 = the player's vehicle or 0; VCS the
        // same from findPlayerVehicle). The player's position: LCS 0x107408;
        // VCS the vehicle's (entity+0x30).
        uint32_t vehicle = 0, playerPos = 0;
        if (g_gps->vcs)
        {
            vehicle = findPlayerVehicle(rdram);
            // The ped/vehicle back-pointers can outlive the ride (the first
            // mission's end leaves the player in the water with them still
            // set: the line followed the abandoned bike), so the game's own
            // in-vehicle test (0x219D50, as the radar uses for ped blips)
            // decides.
            const uint32_t ped = vcsPlayerPed(rdram);
            if (vehicle != 0u && (ped == 0u || lcsCallGuest(rdram, ctx, runtime, 0x00219D50u, sp, {ped}) == 0u))
                vehicle = 0u;
            playerPos = vehicle != 0u ? vehicle + 0x30u : 0u;
            // PS2X_GPS_ONFOOT=1 (testing): on foot too, from the player ped.
            static const bool s_onFoot = std::getenv("PS2X_GPS_ONFOOT") != nullptr;
            if (s_onFoot && vehicle == 0u && ped != 0u)
            {
                vehicle = ped;
                playerPos = ped + 0x30u;
            }
        }
        else
        {
            vehicle = lcsCallGuest(rdram, ctx, runtime, 0x00107278u, sp, {});
            playerPos = lcsCallGuest(rdram, ctx, runtime, 0x00107408u, sp, {});
        }
        // A frame or two without a vehicle or a marker (both can read empty
        // for a moment) keeps the line: it is dropped after 6 in a row.
        const auto blank = [&]()
        {
            if (std::getenv("PS2X_GPS_LOG") && g.blank == 0u)
                std::cerr << "[gps] blank frame: vehicle 0x" << std::hex << vehicle << std::dec << " target "
                          << g.haveTarget << std::endl;
            if (++g.blank < 6u)
                return; // the HUD hook holds the previous line
            g.route.clear();
            gpsRoutePublish(marker, GpsOverlay{});
        };
        if (vehicle == 0u || playerPos == 0u || playerPos >= PS2_RAM_SIZE - 16u)
        {
            blank();
            *ctx = saved;
            return;
        }
        float player[3];
        std::memcpy(player, rdram + playerPos, 12);
        // PS2X_GPS_RECORD=1 (making hand-drawn paths): the player's position
        // each time he has moved 6 units, for the path tables.
        if (static const bool s_record = std::getenv("PS2X_GPS_RECORD") != nullptr; s_record)
        {
            static float s_last[2] = {1e9f, 1e9f};
            if (std::hypot(player[0] - s_last[0], player[1] - s_last[1]) >= 6.0f)
            {
                s_last[0] = player[0];
                s_last[1] = player[1];
                std::cerr << "[gps] rec " << player[0] << "," << player[1] << "," << player[2] << std::endl;
            }
        }
        // PS2X_GPS_PROBE=1 (research): once, 60 frames in, the ground around
        // the player on a 4-unit grid (41x41): height and surface bytes.
        if (static const bool s_probe = std::getenv("PS2X_GPS_PROBE") != nullptr; s_probe && g.frames == 600u)
        {
            for (int j = 20; j >= -20; --j)
            {
                std::cerr << "[gps] probe y" << j * 4 << " (player " << player[0] << "," << player[1] << "," << player[2] << "):";
                for (int i = -20; i <= 20; ++i)
                {
                    float z = 0.0f;
                    uint8_t sf[4] = {};
                    const bool got = gpsGround(rdram, ctx, runtime, sp, player[0] + i * 4.0f, player[1] + j * 4.0f, player[2], z, sf);
                    if (got && i == 0 && (j == 0 || j == 10))
                    {
                        std::cerr << "[gps] probe colpoint " << j << ":";
                        for (uint32_t k = 0; k < 0x60u; ++k)
                            std::cerr << " " << std::hex << int(rdram[sp + 0x120u + k]) << std::dec;
                        std::cerr << std::endl;
                    }
                    if (got)
                        std::cerr << " " << static_cast<int>(z) << "/" << int(sf[0]) << "." << int(sf[1]) << "."
                                  << int(sf[2]) << "." << int(sf[3]);
                    else
                        std::cerr << " -";
                }
                std::cerr << std::endl;
            }
        }

        // The target: PS2X_GPS_TARGET when given (testing), else the mission
        // marker: the blip followed so far while it lasts, else the nearest.
        g.haveTarget = false;
        if (g.envTarget)
        {
            if (g.relative)
            {
                g.envPos[0] += player[0];
                g.envPos[1] += player[1];
                g.envPos[2] = player[2];
                g.relative = false;
            }
            std::copy(g.envPos, g.envPos + 3, g.target);
            g.haveTarget = true;
        }
        else
        {
            float p[3];
            if (g.blip >= 0 && lcsBlipPosition(rdram, ctx, runtime, sp, g.blip, vehicle, p))
            {
                std::copy(p, p + 3, g.target);
                g.haveTarget = true;
            }
            else
            {
                g.blip = -1;
                float best = 1e30f;
                for (int32_t i = 0; i < 75; ++i)
                    if (lcsBlipPosition(rdram, ctx, runtime, sp, i, vehicle, p))
                    {
                        const float d = std::hypot(p[0] - player[0], p[1] - player[1]);
                        if (d < best)
                        {
                            best = d;
                            g.blip = i;
                            std::copy(p, p + 3, g.target);
                            g.haveTarget = true;
                        }
                    }
            }
        }
        if (!g.haveTarget)
            g.seen = 0;
        else if (!g.envTarget)
        {
            if (std::hypot(g.target[0] - g.followed[0], g.target[1] - g.followed[1]) > 30.0f)
            {
                if (std::hypot(g.target[0] - g.seenAt[0], g.target[1] - g.seenAt[1]) > 30.0f)
                    g.seen = 0;
                std::copy(g.target, g.target + 3, g.seenAt);
                g.haveTarget = ++g.seen >= 5u; // (blank() keeps the old line for 6)
            }
            if (g.haveTarget)
            {
                std::copy(g.target, g.target + 3, g.followed);
                g.seen = 0;
            }
        }
        // Arrived (or nothing to go to): no route.
        if (!g.haveTarget)
        {
            blank();
            *ctx = saved;
            return;
        }
        // Arrived: close to the marker, or near it and already closer to it
        // than the route's last road node is (a marker off the road: no line
        // leading back to the road).
        const float toTarget = std::hypot(g.target[0] - player[0], g.target[1] - player[1]);
        bool arrived = toTarget < 25.0f;
        if (!arrived && toTarget < 80.0f && !g.route.empty())
        {
            size_t last = g.route.size() - 1u;
            while (g.route[last][3] == 0.0f && last > 0u)
                --last; // the marker itself and the path to it, after the last node
            const float nodeToTarget = std::hypot(g.target[0] - g.route[last][0], g.target[1] - g.route[last][1]);
            arrived = toTarget < nodeToTarget + 5.0f;
        }
        // Once arrived, it holds for that marker until the player is 100
        // units away (the cleared route would otherwise come straight back).
        const bool sameArrival = std::hypot(g.arrivedFor[0] - g.target[0], g.arrivedFor[1] - g.target[1]) < 5.0f;
        if (arrived)
            std::copy(g.target, g.target + 3, g.arrivedFor);
        else if (sameArrival && toTarget < 100.0f)
            arrived = true;
        if (arrived)
        {
            g.route.clear();
            gpsRoutePublish(marker, GpsOverlay{});
            *ctx = saved;
            return;
        }
        g.blank = 0;
        // Search again twice a second, and at once for a new or moved target.
        // Where the player is on the route: the projection onto the nearest
        // of its first segments. Nodes already passed are dropped, so a new
        // search can keep the route up to where it joins (lcsGpsSearch).
        const auto project = [&](size_t &bestSeg, float bestP[2]) -> float
        {
            bestSeg = 0;
            float bestD = 1e30f;
            bestP[0] = g.route[0][0];
            bestP[1] = g.route[0][1];
            for (size_t k = 0; k + 1 < g.route.size() && k < 8u; ++k)
            {
                const auto &a = g.route[k], &b = g.route[k + 1];
                const float dx = b[0] - a[0], dy = b[1] - a[1], len2 = dx * dx + dy * dy;
                float t = len2 > 1e-6f ? ((player[0] - a[0]) * dx + (player[1] - a[1]) * dy) / len2 : 0.0f;
                t = std::clamp(t, 0.0f, 1.0f);
                const float px = a[0] + dx * t, py = a[1] + dy * t;
                const float d = std::hypot(player[0] - px, player[1] - py);
                if (d < bestD)
                {
                    bestD = d;
                    bestSeg = k;
                    bestP[0] = px;
                    bestP[1] = py;
                }
            }
            return bestD;
        };
        size_t bestSeg = 0;
        float bestP[2] = {};
        g.onRoute = false;
        if (g.route.size() >= 2u)
        {
            g.onRoute = project(bestSeg, bestP) < 20.0f;
            if (g.onRoute && bestSeg > 0u)
                g.route.erase(g.route.begin(), g.route.begin() + static_cast<long>(bestSeg));
        }
        const bool inBaxter = gpsInBaxter(player), targetInBaxter = gpsInBaxter(g.target);
        if (inBaxter && targetInBaxter)
        {
            // Both in Fort Baxter: the hand-drawn lanes only.
            if (g.frames - g.lastSearch >= 15u || g.route.size() < 2u)
            {
                g.lastSearch = g.frames;
                g.route.clear();
                for (const auto &q : gpsBaxterPath(player, gpsBaxterNearest(g.target)))
                    g.route.push_back({q[0], q[1], q[2], 1.0f});
                g.route.push_back({g.target[0], g.target[1], g.target[2], 0.0f});
                std::copy(g.target, g.target + 3, g.routedTo);
            }
        }
        else if (g.route.empty() || g.frames - g.lastSearch >= 15u ||
                 std::hypot(g.target[0] - g.routedTo[0], g.target[1] - g.routedTo[1]) > 30.0f)
        {
            g.lastSearch = g.frames;
            lcsGpsSearch(rdram, ctx, runtime, sp, player, g);
        }

        // The line starts at the player's projection (not at the player,
        // which the radar arrow covers), so it does not jump between searches.
        // Off the road (over 15 units from the route: a car park, a yard, a
        // base), the line instead runs from the player along the grid path to
        // whichever road node within 240 units is cheapest to reach (the
        // nearest one can be behind a wall: the first mission's base), and the
        // road route starts there (g.startOverride, searched again at once).
        // The grid path is searched again when the player has moved 20 units.
        std::vector<std::array<float, 3>> line; // x, y, lanes
        bool approached = false;
        // (Also with no route yet: the nearest node can be on a piece of road
        // not joined to the target's, so the first search fails.)
        if (inBaxter && !targetInBaxter)
        {
            // Out of Fort Baxter (VCS): the hand-drawn lanes to the exit gate,
            // then the roads from the road node by it.
            if (std::hypot(player[0] - g.approachFrom[0], player[1] - g.approachFrom[1]) > 6.0f)
            {
                std::copy(player, player + 3, g.approachFrom);
                g.approach = gpsBaxterPath(player, gps_baxter::kBaxterExit);
                g.approach.insert(g.approach.begin(), {player[0], player[1], player[2]});
                const auto &e = gps_baxter::kBaxterNodes[gps_baxter::kBaxterExit];
                const float at[3] = {e[0], e[1], e[2]};
                const int32_t node = gpsNearestCarNode(rdram, at);
                if (node != g.startOverride)
                {
                    g.startOverride = node;
                    g.lastSearch = g.frames - 1000u;
                }
            }
            if (g.approach.size() >= 2u && g.route.size() >= 2u)
            {
                approached = true;
                line.push_back({player[0], player[1], 1.0f});
                for (size_t k = 1; k < g.approach.size(); ++k)
                    line.push_back({g.approach[k][0], g.approach[k][1], 1.0f});
                for (size_t k = 0; k < g.route.size(); ++k)
                    line.push_back({g.route[k][0], g.route[k][1], g.route[k][3]});
            }
        }
        else if (!inBaxter && (g.route.size() < 2u || project(bestSeg, bestP) > 15.0f))
        {
            if (std::hypot(player[0] - g.approachFrom[0], player[1] - g.approachFrom[1]) > 20.0f)
            {
                std::copy(player, player + 3, g.approachFrom);
                g.approach.clear();
                uint32_t paths = 0, nodes = 0, numCar = 0;
                std::memcpy(&paths, rdram + g_gps->pathsPtr, 4);
                if (paths != 0u && paths < PS2_RAM_SIZE - 0x8000u)
                {
                    std::memcpy(&nodes, rdram + paths, 4);
                    std::memcpy(&numCar, rdram + paths + g_gps->carCountOff, 4);
                }
                std::vector<std::array<float, 3>> goals;
                std::vector<int32_t> goalNode;
                // Only nodes the road route can continue from: those joined
                // to the car node nearest the target (the road graph has
                // separate pieces, e.g. a 10-node one north of the base).
                std::vector<uint8_t> joined;
                uint32_t links = 0;
                if (paths != 0u && paths < PS2_RAM_SIZE - 0x8000u)
                    std::memcpy(&links, rdram + paths + g_gps->linksOff, 4);
                numCar = std::min<uint32_t>(numCar, 0x4000u);
                if (nodes != 0u && nodes + 0x4000u * g_gps->nodeSize <= PS2_RAM_SIZE && links != 0u &&
                    links < PS2_RAM_SIZE)
                {
                    int32_t near = -1;
                    float best = 1e30f;
                    for (uint32_t k = 0; k < numCar; ++k)
                    {
                        float q[3];
                        gpsNodePos(rdram, nodes, static_cast<int32_t>(k), q);
                        const float dd = std::hypot(q[0] - g.target[0], q[1] - g.target[1]);
                        if (dd < best)
                        {
                            best = dd;
                            near = static_cast<int32_t>(k);
                        }
                    }
                    joined.assign(numCar, 0);
                    std::vector<int32_t> stack;
                    if (near >= 0)
                    {
                        joined[static_cast<size_t>(near)] = 1;
                        stack.push_back(near);
                    }
                    while (!stack.empty())
                    {
                        const int32_t c = stack.back();
                        stack.pop_back();
                        int16_t first = 0;
                        int count = 0;
                        gpsNodeLinks(rdram, nodes, c, first, count);
                        for (int l = 0; first >= 0 && l < count; ++l)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, rdram + ((links + static_cast<uint32_t>(first + l) * 2u) & (PS2_RAM_SIZE - 2u)), 2);
                            const uint32_t m = raw & 0x3FFFu;
                            if (m < numCar && !joined[m])
                            {
                                joined[m] = 1;
                                stack.push_back(static_cast<int32_t>(m));
                            }
                        }
                    }
                }
                if (!joined.empty())
                    for (uint32_t k = 0; k < numCar; ++k)
                    {
                        float q[3];
                        gpsNodePos(rdram, nodes, static_cast<int32_t>(k), q);
                        if (joined[k] && std::fabs(q[0] - player[0]) < 236.0f && std::fabs(q[1] - player[1]) < 236.0f)
                        {
                            goals.push_back({q[0], q[1], q[2]});
                            goalNode.push_back(static_cast<int32_t>(k));
                        }
                    }
                int reached = -1;
                g.approach = gpsGridPath(rdram, ctx, runtime, sp, player, goals, reached);
                const int32_t node = reached >= 0 ? goalNode[static_cast<size_t>(reached)] : -1;
                if (std::getenv("PS2X_GPS_LOG"))
                {
                    std::cerr << "[gps] approach to node " << node << ":";
                    for (const auto &q : g.approach)
                        std::cerr << " (" << q[0] << "," << q[1] << ")";
                    std::cerr << std::endl;
                }
                if (node != g.startOverride)
                {
                    g.startOverride = node;
                    g.lastSearch = g.frames - 1000u; // the road route from there, next frame
                }
            }
            if (g.approach.size() >= 2u && g.route.size() >= 2u)
            {
                approached = true;
                line.push_back({player[0], player[1], 1.0f}); // from the player, as he moves
                for (size_t k = 1; k + 1 < g.approach.size(); ++k)
                    line.push_back({g.approach[k][0], g.approach[k][1], 1.0f});
                for (size_t k = 0; k < g.route.size(); ++k)
                    line.push_back({g.route[k][0], g.route[k][1], g.route[k][3]});
            }
        }
        else
        {
            g.approach.clear();
            g.startOverride = -1;
            g.approachFrom[0] = 1e9f; // search afresh when off the road again
        }
        if (g.route.size() >= 2u && !approached)
        {
            project(bestSeg, bestP);
            line.push_back({bestP[0], bestP[1], g.route[bestSeg + 1][3]});
            for (size_t k = bestSeg + 1; k < g.route.size(); ++k)
                line.push_back({g.route[k][0], g.route[k][1], g.route[k][3]});
        }

        // World -> radar space (0x118E88, the radar's own transform). It is
        // affine, as is radar -> screen (0x118A50), so segments are clipped
        // in radar space, where the radar is the unit circle whatever the
        // screen's aspect: inside the rim, and clear of the player's arrow.
        const uint32_t pIn = sp + 0x40u, pRadar = sp + 0x50u, pScreen = sp + 0x60u;
        const auto guestToRadar = [&](float wx, float wy)
        {
            const float w[2] = {wx, wy};
            std::memcpy(rdram + pIn, w, 8);
            if (g_gps->vcs) // 0x114C98(radar, out, in), $f12 = 1 (the radar's own scale)
                lcsCallGuest(rdram, ctx, runtime, 0x00114C98u, sp, {radarObj, pRadar, pIn}, 1.0f);
            else
                lcsCallGuest(rdram, ctx, runtime, 0x00118E88u, sp, {pRadar, pIn});
            std::array<float, 2> r;
            std::memcpy(r.data(), rdram + pRadar, 8);
            return r;
        };
        // World -> radar is affine too: sampled at the player and 100 units
        // along each axis, checked (the player near the centre, both axes the
        // same length) and applied here, as radar -> screen below.
        static float s_w2r[6] = {};
        static bool s_w2rOk = false;
        {
            const auto o0 = guestToRadar(player[0], player[1]), ox = guestToRadar(player[0] + 100.0f, player[1]),
                       oy = guestToRadar(player[0], player[1] + 100.0f);
            float a[6] = {0.0f, (ox[0] - o0[0]) / 100.0f, (oy[0] - o0[0]) / 100.0f,
                          0.0f, (ox[1] - o0[1]) / 100.0f, (oy[1] - o0[1]) / 100.0f};
            a[0] = o0[0] - a[1] * player[0] - a[2] * player[1];
            a[3] = o0[1] - a[4] * player[0] - a[5] * player[1];
            const float lx = std::hypot(a[1], a[4]), ly = std::hypot(a[2], a[5]);
            bool good = std::hypot(o0[0], o0[1]) < 0.5f && lx > 1e-5f && std::fabs(lx - ly) < lx * 0.05f;
            for (float v : a)
                good = good && std::isfinite(v);
            if (good)
            {
                std::copy(a, a + 6, s_w2r);
                s_w2rOk = true;
            }
        }
        if (!s_w2rOk)
        {
            *ctx = saved;
            return;
        }
        const auto toRadar = [&](const std::array<float, 3> &w)
        { return std::array<float, 2>{s_w2r[0] + s_w2r[1] * w[0] + s_w2r[2] * w[1], s_w2r[3] + s_w2r[4] * w[0] + s_w2r[5] * w[1]}; };
        const auto guestToScreen = [&](float x, float y)
        {
            const float r[2] = {x, y};
            std::memcpy(rdram + pRadar, r, 8);
            if (g_gps->vcs) // 0x114758(radar, out, in)
                lcsCallGuest(rdram, ctx, runtime, 0x00114758u, sp, {radarObj, pScreen, pRadar});
            else
                lcsCallGuest(rdram, ctx, runtime, 0x00118A50u, sp, {pScreen, pRadar, 0u});
            std::array<float, 3> s{};
            std::memcpy(s.data(), rdram + pScreen, 8);
            return s;
        };
        // Radar -> screen is affine. The guest call now and then leaves its
        // output unwritten (a one-frame line from the screen corner, seen as
        // a blink), so it is sampled at three points, checked (the radar's
        // centre on screen, both axes of similar non-zero size) and applied
        // here; a bad sample keeps the last good transform.
        static float s_aff[6] = {}; // sx = a0 + a1 x + a2 y, sy = a3 + a4 x + a5 y
        static bool s_affOk = false;
        {
            const auto o0 = guestToScreen(0.0f, 0.0f), ox = guestToScreen(1.0f, 0.0f), oy = guestToScreen(0.0f, 1.0f);
            const float a[6] = {o0[0], ox[0] - o0[0], oy[0] - o0[0], o0[1], ox[1] - o0[1], oy[1] - o0[1]};
            const float lx = std::hypot(a[1], a[4]), ly = std::hypot(a[2], a[5]);
            bool good = o0[0] > 1.0f && o0[0] < 479.0f && o0[1] > 1.0f && o0[1] < 271.0f && lx > 2.0f && ly > 2.0f &&
                        lx < 200.0f && ly < 200.0f && lx < ly * 3.0f && ly < lx * 3.0f;
            for (float v : a)
                good = good && std::isfinite(v);
            if (good)
            {
                std::copy(a, a + 6, s_aff);
                s_affOk = true;
            }
        }
        if (!s_affOk)
        {
            *ctx = saved;
            return;
        }
        const auto toScreen = [&](float x, float y)
        { return std::array<float, 3>{s_aff[0] + s_aff[1] * x + s_aff[2] * y, s_aff[3] + s_aff[4] * x + s_aff[5] * y, 0.0f}; };
        // Road width on the radar: lanes x 5 world units, in HUD units
        // (vertical radar scale; the host scales by its vertical factor).
        // From the two transforms in use (world -> radar, radar -> screen),
        // so it does not depend on where each game keeps the radar's range
        // (VCS's read wrong: every road at the minimum width).
        const float radarPerWorld = std::hypot(s_w2r[2], s_w2r[5]);
        const float hudPerWorld = radarPerWorld * std::hypot(s_aff[2], s_aff[5]);
        const auto withWidth = [&](std::array<float, 3> s, float ln)
        {
            s[2] = ln * 5.0f * hudPerWorld;
            return s;
        };
        static const float kRimIn = 0.11f, kRimOut = 0.9f;
        GpsOverlay o;
        if (g_gps->vcs) // VCS pink, from the VCS logo
        {
            o.color[0] = 230;
            o.color[1] = 90;
            o.color[2] = 158;
        }
        bool open = false; // the last point emitted continues into the next piece
        std::array<float, 2> prev{};
        std::vector<std::array<float, 2>> radar;
        radar.reserve(line.size());
        for (const auto &w : line)
            radar.push_back(toRadar(w));
        // Stop short of the mission marker as of the player's arrow: cut the
        // line where it first enters a circle around the target's blip.
        {
            static const float kMarkerR = 0.1f;
            const std::array<float, 3> tw{g.target[0], g.target[1], 0.0f};
            const std::array<float, 2> tr = toRadar(tw);
            for (size_t k = radar.size(); k-- > 1;)
            {
                const float ax = radar[k - 1][0] - tr[0], ay = radar[k - 1][1] - tr[1];
                const float bx = radar[k][0] - tr[0], by = radar[k][1] - tr[1];
                if (std::hypot(bx, by) >= kMarkerR)
                    break; // this end is already clear of the marker
                if (std::hypot(ax, ay) < kMarkerR)
                {
                    radar.pop_back(); // the whole segment is inside
                    line.pop_back();
                    continue;
                }
                // a outside, b inside: move b to where the segment meets the circle.
                const float dx = bx - ax, dy = by - ay, A = dx * dx + dy * dy, B = 2.0f * (ax * dx + ay * dy),
                            C = ax * ax + ay * ay - kMarkerR * kMarkerR;
                const float disc = std::max(0.0f, B * B - 4.0f * A * C);
                const float t = A > 1e-12f ? (-B - std::sqrt(disc)) / (2.0f * A) : 0.0f;
                radar[k][0] = radar[k - 1][0] + dx * t;
                radar[k][1] = radar[k - 1][1] + dy * t;
                break;
            }
            if (radar.size() < 2u)
                radar.clear();
        }
        for (size_t k = 0; k < radar.size() && o.points.size() < 4000u; ++k)
        {
            const std::array<float, 2> cur = radar[k];
            if (k > 0)
            {
                float pieces[2][2];
                const int n = lcsClipRing(prev.data(), cur.data(), kRimIn, kRimOut, pieces);
                for (int p = 0; p < n; ++p)
                {
                    const float t0 = pieces[p][0], t1 = pieces[p][1];
                    const float dx = cur[0] - prev[0], dy = cur[1] - prev[1];
                    if (!(open && t0 <= 0.0f))
                    {
                        if (!o.points.empty())
                            o.points.push_back({NAN, NAN, 0.0f});
                        o.points.push_back(withWidth(toScreen(prev[0] + dx * t0, prev[1] + dy * t0), line[k][2]));
                    }
                    o.points.push_back(withWidth(toScreen(prev[0] + dx * t1, prev[1] + dy * t1), line[k][2]));
                    open = t1 >= 1.0f;
                }
                if (n == 0)
                    open = false;
            }
            prev = cur;
        }
        static const bool s_log = std::getenv("PS2X_GPS_LOG") != nullptr;
        if (s_log)
        {
            // Sudden changes in the drawn line: its start jumping or its
            // length changing by half from one frame to the next.
            static std::array<float, 3> s_first{};
            static size_t s_count = 0;
            if (!o.points.empty() && s_count >= 2u &&
                (std::hypot(o.points[0][0] - s_first[0], o.points[0][1] - s_first[1]) > 4.0f ||
                 o.points.size() * 2u < s_count || o.points.size() > s_count * 2u))
                std::cerr << "[gps] line jump: points " << s_count << " -> " << o.points.size() << ", start ("
                          << s_first[0] << "," << s_first[1] << ") -> (" << o.points[0][0] << "," << o.points[0][1]
                          << "), route " << g.route.size() << " onRoute " << g.onRoute << " (queue " << g_gpsQueueHead
                          << ")" << std::endl;
            if (!o.points.empty())
                s_first = o.points[0];
            s_count = o.points.size();
        }
        if (s_log && o.points.size() < 2u)
        {
            std::cerr << "[gps] empty line: route " << g.route.size() << " line " << line.size() << " radar "
                      << radar.size() << " (queue " << g_gpsQueueHead << ")";
            for (size_t k = 0; k < radar.size() && k < 3u; ++k)
                std::cerr << " r" << k << "=(" << radar[k][0] << "," << radar[k][1] << ")";
            std::cerr << " w2r " << s_w2r[0] << "," << s_w2r[1] << "," << s_w2r[2] << "," << s_w2r[3] << ","
                      << s_w2r[4] << "," << s_w2r[5] << " aff " << s_aff[0] << "," << s_aff[1] << "," << s_aff[2]
                      << "," << s_aff[3] << "," << s_aff[4] << "," << s_aff[5] << std::endl;
        }
        if (s_log && (g.frames % 60u) == 0u)
            std::cerr << "[gps] frame " << g.frames << " vehicle 0x" << std::hex << vehicle << std::dec << " blip "
                      << g.blip << " route " << g.route.size() << " line " << line.size() << " points "
                      << o.points.size() << std::endl;
        gpsRoutePublish(marker, std::move(o));
        *ctx = saved;
    }

    std::atomic<uint8_t *> g_lcsRdram{nullptr}; // set each frame (lcsWeaponWheelFrame)

    // ---- Pause map: mouse and faster scrolling (LCS) -----------------------
    // The pause map scrolls under its crosshair: five floats at 0x634A98, the
    // zoom, the map's place (+right, +down) and the crosshair's distance from
    // the middle; the radar draw runs while it draws (0x634760 set). The mouse
    // moves the view 1:1 (window thread -> pending motion, applied here on the
    // game thread); the game's own key / stick step is multiplied by the setting.
    std::atomic<int64_t> g_lcsMapDrawnAtMs{0};
    std::atomic<float> g_lcsMapMouseX{0.0f}, g_lcsMapMouseY{0.0f};
    int64_t lcsNowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    // The pause menu with the mouse (window thread, every pad read while the
    // mouse is captured). Tab: word 0x634610 (0 = no menu; 1 Map, 2 Brief, 3
    // Game, 4 Stats on the top row, 5 Controls, 6 Audio, 7 Display below;
    // Right cycles within a row, Down / Up change row). Interactive map:
    // byte 0x634BC4. The tab bar's boxes are measured from the menu (game
    // screen units, 640 x 448).
    struct LcsTabBox { int tab; float x0, x1, y0, y1; };
    const LcsTabBox kLcsTabs[] = {
        {1, 193, 239, 382, 407}, {2, 239, 305, 382, 407}, {3, 305, 363, 382, 407}, {4, 363, 427, 382, 407},
        {5, 167, 255, 407, 432}, {6, 255, 316, 407, 432}, {7, 316, 456, 407, 432}}; // the lower row with "Display and PC"
    float g_lcsCursorX = 320.0f, g_lcsCursorY = 224.0f;
    // The frontend's current screen (word 0x634B98). Each tab's own page:
    // Map 7, Brief 2, Game 1, Stats 0, Controls 3, Audio 4, Display 5
    // (indexed by tab). Measured from RAM dumps and frames (2026-12-04).
    constexpr uint32_t kLcsTabScreen[8] = {~0u, 7u, 2u, 1u, 0u, 3u, 4u, 5u};
    // The row under the cursor on a tab's option page (row centres and half
    // heights measured from the pages, game screen units); rows from
    // crossFrom on open with Cross, the others step their value (Right).
    int lcsPageRowAt(uint32_t tab, float x, float y, int &crossFrom)
    {
        struct Rows { float y0, step, half; int count, crossFrom; };
        Rows r{};
        switch (tab)
        {
        case 3u: r = {124.0f, 50.0f, 20.0f, 3, 0}; break;   // Load / New / Delete
        case 5u: r = {58.5f, 24.5f, 12.0f, 4, 4}; break;    // Controls
        case 6u: r = {76.0f, 33.5f, 16.0f, 2, 3}; break;    // Audio: two volumes, station below
        case 7u: r = {76.0f, 33.0f, 16.0f, 6, 5}; break;    // Display: Screen Position opens
        default: return -1;
        }
        crossFrom = r.crossFrom;
        if (x <= 100.0f || x >= 540.0f)
            return -1;
        int row = -1;
        for (int i = 0; i < r.count; ++i)
            if (std::fabs(y - (r.y0 + r.step * static_cast<float>(i))) <= r.half)
                row = i;
        if (tab == 6u && std::fabs(y - 174.0f) <= 16.0f)
            row = 2; // Radio Station, set apart from the volumes
        return row;
    }
    // The row under the cursor on the save screens (game screen units,
    // measured from frames 2026-12-04; the row word counts the screen's
    // entries, heading included). Lists: Load 58 and Delete 59 (row 0 the
    // heading, slots 1-8, Cancel 9) and the safehouse's Save 44 (slots 0-7,
    // Cancel 8): slot k at 124.6 + 24.9 k, Cancel at 339.7. Questions (row 0
    // the question): Load? 28 No 257 / Yes 299 (two-line question); Delete?
    // 29, Save? 42 (Save Game / Cancel), Overwrite? 45 at 273.5 / 298.5.
    // Other screens are not known (known = false).
    int lcsDialogRowAt(uint32_t screen, float x, float y, bool &known)
    {
        known = true;
        const auto near = [y](float centre, float half) { return std::fabs(y - centre) <= half; };
        const bool inX = x > 100.0f && x < 540.0f;
        switch (screen)
        {
        case 44u:
        case 58u:
        case 59u:
        {
            const int first = screen == 44u ? 0 : 1;
            if (!inX)
                return -1;
            for (int k = 0; k < 8; ++k)
                if (near(124.6f + 24.9f * static_cast<float>(k), 12.4f))
                    return first + k;
            return near(339.7f, 12.0f) ? first + 8 : -1;
        }
        case 28u:
            return !inX ? -1 : near(257.0f, 14.0f) ? 1 : near(299.0f, 14.0f) ? 2 : -1;
        case 29u:
        case 42u:
        case 45u:
            return !inX ? -1 : near(273.5f, 12.4f) ? 1 : near(298.5f, 12.4f) ? 2 : -1;
        default:
            known = false;
            return -1;
        }
    }
    // (After the Cross that entered the page is released: a held Cross
    // presses nothing new.)
    struct LcsPendingRow { int tab = 0, row = -1; int64_t fromMs = 0, untilMs = 0; };
    LcsPendingRow g_lcsPendingRow;
    // The mouse writes the selection itself, which is silent: the menu's next
    // frame (lcsMenuProcess) plays the sound the keys make.
    std::atomic<bool> g_lcsMenuMoveSound{false};
    bool lcsMapOpen()
    {
        const uint8_t *rdram = g_lcsRdram.load(std::memory_order_acquire);
        return rdram != nullptr && rdram[0x003D9CB4u] != 0u && !ps2RetryScreenIsOpen() && vcsRead32(rdram, 0x00634610u) == 1u &&
               rdram[0x00634BC4u] != 0u && lcsNowMs() - g_lcsMapDrawnAtMs.load() < 150;
    }
    bool lcsMapMouseHook(float dx, float dy, bool click)
    {
        const uint8_t *rdram = g_lcsRdram.load(std::memory_order_acquire);
        // Only while the pause menu is up (its own flag: the tab word keeps
        // its value after the menu closes).
        // (The retry screen also uses that pause; the menu is not up then.)
        const uint32_t tab = rdram != nullptr && rdram[0x003D9CB4u] != 0u && !ps2RetryScreenIsOpen()
                                 ? vcsRead32(rdram, 0x00634610u)
                                 : 0u;
        if (rdram == nullptr || tab < 1u || tab > 7u)
        {
            ps2PadSetMenuCursor(false, 0.0f, 0.0f);
            g_lcsPendingRow = {};
            return false;
        }
        if (lcsMapOpen())
        {
            // The map follows the mouse; a click places the target (Square).
            ps2PadSetMenuCursor(false, 0.0f, 0.0f);
            g_lcsMapMouseX.store(g_lcsMapMouseX.load() + dx);
            g_lcsMapMouseY.store(g_lcsMapMouseY.load() + dy);
            if (click)
                ps2PadInjectPress(15, 4); // Square: the target
            if (IsMouseButtonPressed(MOUSE_BUTTON_RIGHT))
                ps2PadInjectPress(14, 4); // Cross: the legend on / off
            return true;
        }
        g_lcsCursorX = std::clamp(g_lcsCursorX + dx, 0.0f, 639.0f);
        g_lcsCursorY = std::clamp(g_lcsCursorY + dy, 0.0f, 447.0f);
        ps2PadSetMenuCursor(true, g_lcsCursorX, g_lcsCursorY);
        const bool rightClick = IsMouseButtonPressed(MOUSE_BUTTON_RIGHT);
        const bool moved = dx != 0.0f || dy != 0.0f || click;
        uint8_t *const ram = const_cast<uint8_t *>(rdram);
        // One sound for each row the cursor comes to, also when the game does
        // not take the row and this writes it again with every motion.
        const auto hovered = [](int what)
        {
            static int s_last = -1;
            return std::exchange(s_last, what) != what;
        };
        const auto selectRow = [&](int row)
        {
            const uint32_t want = static_cast<uint32_t>(row);
            const bool arrived = hovered(static_cast<int>(vcsRead32(rdram, 0x00634B98u)) * 100 + row);
            if (vcsRead32(rdram, 0x00634B9Cu) != want)
            {
                std::memcpy(ram + 0x00634B9Cu, &want, 4);
                if (arrived)
                    g_lcsMenuMoveSound.store(true);
            }
        };
        // Another screen over the tab's own page: the save and load lists
        // and their questions, or a message. Hovering a row selects it and a
        // click chooses it (Cross); elsewhere a click is Cross on what is
        // selected (messages: OK). Right click is Back everywhere.
        const uint32_t screen = vcsRead32(rdram, 0x00634B98u);
        if (screen != kLcsTabScreen[tab])
        {
            if (rightClick)
            {
                ps2PadInjectPress(12, 4);
                return true;
            }
            bool known = false;
            const int row = lcsDialogRowAt(screen, g_lcsCursorX, g_lcsCursorY, known);
            if (row >= 0 && moved)
                selectRow(row);
            if (click && (row >= 0 || !known))
                ps2PadInjectPress(14, 4);
            return true;
        }
        const bool inPage = rdram[0x00634BC4u] != 0u;
        // Inside an option page (0x634BC4 set; Game, Controls, Audio, Display):
        // hovering a row selects it (the row word 0x634B9C), a click changes
        // its value (Right) or opens it (Cross: Game's list, Screen Position),
        // the wheel steps the value (Right / Left).
        if (inPage && tab != 1u)
        {
            if (rightClick)
            {
                ps2PadInjectPress(12, 4); // Back to the tabs
                return true;
            }
            int crossFrom = 0;
            int row = lcsPageRowAt(tab, g_lcsCursorX, g_lcsCursorY, crossFrom);
            bool act = click;
            // A click on this row in the tab's preview opened the page: do it.
            const int64_t nowMs = lcsNowMs();
            if (g_lcsPendingRow.tab == static_cast<int>(tab) && nowMs >= g_lcsPendingRow.fromMs &&
                nowMs < g_lcsPendingRow.untilMs)
            {
                row = g_lcsPendingRow.row;
                act = true;
                g_lcsPendingRow = {};
            }
            if (row >= 0)
            {
                if (moved || act)
                    selectRow(row);
                const float wheel = GetMouseWheelMove();
                if (act)
                    ps2PadInjectPress(row >= crossFrom ? 14 : 5, 4); // Cross, or Right
                else if (wheel > 0.0f)
                    ps2PadInjectPress(5, 4);
                else if (wheel < 0.0f)
                    ps2PadInjectPress(7, 4);
            }
            return true; // the page: no tab clicks, no Enter-anywhere
        }
        // The tabs: hovering one shows its page, a click on it enters the
        // page; a click on a row of the shown page enters it and uses that
        // row (as VCS). Right click is Back (closes the menu).
        if (rightClick && !inPage)
        {
            ps2PadInjectPress(12, 4);
            return true;
        }
        int hoveredTab = 0;
        for (const LcsTabBox &b : kLcsTabs)
            if (g_lcsCursorX >= b.x0 && g_lcsCursorX < b.x1 && g_lcsCursorY >= b.y0 && g_lcsCursorY < b.y1)
                hoveredTab = b.tab;
        if (hoveredTab != 0)
        {
            if (static_cast<int>(tab) != hoveredTab)
            {
                const uint32_t want = static_cast<uint32_t>(hoveredTab);
                std::memcpy(ram + 0x00634610u, &want, 4);
                g_lcsMenuMoveSound.store(true);
            }
            else if (click)
                ps2PadInjectPress(14, 4);
            return true;
        }
        if (click && g_lcsCursorY < 370.0f)
        {
            int crossFrom = 0;
            const int row = tab != 1u ? lcsPageRowAt(tab, g_lcsCursorX, g_lcsCursorY, crossFrom) : -1;
            if (row >= 0)
                g_lcsPendingRow = {static_cast<int>(tab), row, lcsNowMs() + 150, lcsNowMs() + 800};
            ps2PadInjectPress(14, 4);
        }
        return true;
    }
    // The pause menu takes the mouse as soon as it opens (as VCS), so the
    // cursor shows without a first click (which would also act on the menu).
    bool lcsMenuWantsCapture()
    {
        const uint8_t *rdram = g_lcsRdram.load(std::memory_order_acquire);
        if (rdram == nullptr || rdram[0x003D9CB4u] == 0u || ps2RetryScreenIsOpen())
            return false;
        const uint32_t tab = vcsRead32(rdram, 0x00634610u);
        return tab >= 1u && tab <= 7u;
    }
    // Moves the view over the map as the game's own keys do (0x3400C0-0x3406CC):
    // the crosshair, when off the middle, comes back to it first; then the map
    // slides under it up to its edge; then the crosshair goes on alone. move:
    // + right / down.
    void lcsMapMove(float &map, float &cross, float move, float middle, float half, float reach)
    {
        if (cross != 0.0f && (cross > 0.0f) != (move > 0.0f))
        {
            const float back = std::copysign(std::min(std::fabs(move), std::fabs(cross)), move);
            cross = std::fabs(back) == std::fabs(cross) ? 0.0f : cross + back;
            move -= back;
        }
        if (move == 0.0f)
            return;
        if (cross == 0.0f)
        {
            const float to = move > 0.0f ? std::max(map - move, std::min(map, middle - half))
                                         : std::min(map - move, std::max(map, middle + half));
            move -= map - to;
            map = to;
        }
        cross = std::clamp(cross + move, -reach, reach);
    }
    void lcsMapFrame(uint8_t *rdram)
    {
        g_lcsMapDrawnAtMs.store(lcsNowMs());
        struct View
        {
            float scale, mapX, mapY, crossX, crossY; // the crosshair: from the middle
        };
        constexpr uint32_t kView = 0x00634A98u;
        static View s_last{};
        static int64_t s_lastAt = 0;
        static float s_pushX = 0.0f, s_pushY = 0.0f;
        View v{};
        std::memcpy(&v, rdram + kView, sizeof(v));
        // The middle of the map's picture (the game draws it 480 x 272), and
        // how far the map may go (0x3464D0: 3/4 as high without wide screen).
        int32_t middleX = 240;
        std::memcpy(&middleX, rdram + 0x003D8ECCu, 4);
        const float halfX = v.scale - 130.0f, halfY = v.scale * (rdram[0x003D8B8Au] != 0u ? 1.0f : 0.75f) - 130.0f;
        float dx = 0.0f, dy = 0.0f;
        const int64_t now = lcsNowMs();
        // Only while the keys / stick scroll: zooming moves the map as well
        // (also entering the interactive map), which must not be multiplied.
        if (now - s_lastAt < 200 && ps2PadDirectionHeld() && v.scale == s_last.scale)
        {
            const float more = std::clamp(ps2HostSettings().mapScrollSpeed, 1.0f, 8.0f) - 1.0f;
            const float gx = (v.crossX - s_last.crossX) - (v.mapX - s_last.mapX);
            const float gy = (v.crossY - s_last.crossY) - (v.mapY - s_last.mapY);
            // Against the last push: the game took the crosshair back to the
            // edge of the city (0x3406D0), which is no scrolling.
            if (std::fabs(gx) < 30.0f && gx * s_pushX >= 0.0f)
                dx += gx * more;
            if (std::fabs(gy) < 30.0f && gy * s_pushY >= 0.0f)
                dy += gy * more;
        }
        s_pushX = dx;
        s_pushY = dy;
        // The mouse motion, as the map follows it. PS2X_MAP_MOUSE_TEST=<dx>,<dy>
        // (scripted): that much fake mouse motion every map frame.
        if (static const char *s_fake = std::getenv("PS2X_MAP_MOUSE_TEST"); s_fake != nullptr)
        {
            float fx = 0.0f, fy = 0.0f;
            if (std::sscanf(s_fake, "%f,%f", &fx, &fy) == 2)
                lcsMapMouseHook(fx, fy, false);
        }
        constexpr float kToMap = 272.0f / 448.0f; // the mouse comes in lines of 448
        dx += g_lcsMapMouseX.exchange(0.0f) * kToMap;
        dy += g_lcsMapMouseY.exchange(0.0f) * kToMap;
        if (std::isfinite(v.scale) && std::isfinite(dx) && std::isfinite(dy) && (dx != 0.0f || dy != 0.0f))
        {
            lcsMapMove(v.mapX, v.crossX, dx, static_cast<float>(middleX), halfX, 239.0f);
            lcsMapMove(v.mapY, v.crossY, dy, 114.0f, halfY, 112.0f);
            std::memcpy(rdram + kView, &v, sizeof(v));
        }
        if (static const bool s_trace = std::getenv("PS2X_MAP_SCROLL_TRACE") != nullptr; s_trace && (dx != 0.0f || dy != 0.0f))
            std::cerr << "[map scroll] move " << dx << "," << dy << " scale " << v.scale << " map " << v.mapX << "," << v.mapY
                      << " crosshair " << v.crossX << "," << v.crossY << " middle " << middleX << std::endl;
        s_last = v;
        s_lastAt = now;
    }

    // "PC Options" in the games' own pause menu: the Display page's "Screen
    // Position" row (it moved the picture on a television) opens the settings
    // menu instead. The row keeps its place, font and cursor; its name and the
    // page's are changed in the loaded GXT, whose entries are {uint32 text,
    // char[8] key}. The new texts lie at the end of the memory below the game
    // (the runtime's own guest allocations start at its other end).
    struct GxtRename
    {
        const char *key, *from, *to;
        uint32_t text;      // where the new text goes
        uint32_t entry = 0; // found
        int cooldown = 0;
    };
    void gxtRename(uint8_t *rdram, GxtRename &r)
    {
        const auto isKey = [&](uint32_t entry)
        { return std::strncmp(reinterpret_cast<const char *>(rdram + entry + 4u), r.key, 8u) == 0; };
        if (r.entry != 0u && isKey(r.entry) && vcsRead32(rdram, r.entry) == r.text)
            return;
        r.entry = 0; // not loaded yet, or loaded again
        if (r.cooldown-- > 0)
            return;
        r.cooldown = 60;
        const size_t length = std::strlen(r.from) + 1u;
        for (uint32_t a = 0x00100000u; a + 12u < PS2_GUEST_RAM_SIZE; a += 4u)
        {
            if (rdram[a + 4u] != static_cast<uint8_t>(r.key[0]) || !isKey(a))
                continue;
            const uint32_t text = vcsRead32(rdram, a);
            if (text < 0x00100000u || text > PS2_RAM_SIZE - length * 2u)
                continue;
            bool same = true;
            for (size_t i = 0; i < length && same; ++i)
                same = rdram[text + i * 2u] == static_cast<uint8_t>(r.from[i]) && rdram[text + i * 2u + 1u] == 0u;
            if (!same)
                continue;
            for (size_t i = 0; i <= std::strlen(r.to); ++i)
            {
                rdram[r.text + i * 2u] = static_cast<uint8_t>(r.to[i]);
                rdram[r.text + i * 2u + 1u] = 0u;
            }
            std::memcpy(rdram + a, &r.text, 4);
            r.entry = a;
            r.cooldown = 0;
            std::cerr << "[menu] pause menu: \"" << r.from << "\" is now \"" << r.to << "\"" << std::endl;
            return;
        }
    }
    void pcOptionsOpen()
    {
        g_ps2SettingsMenuOpen.store(true, std::memory_order_relaxed);
        std::cerr << "[menu] settings opened from the pause menu" << std::endl;
    }
    PS2Runtime::RecompiledFunction g_lcsOrigMenuProcess = nullptr; // 0x339200, each frame of the pause menu
    void lcsPcOptionsFrame(uint8_t *rdram)
    {
        if (rdram[0x003D9CB4u] == 0u)
            return;
        static GxtRename s_texts[] = {{"FED_POS", "SCREEN POSITION", "PC OPTIONS", 0x000FFF00u},
                                      {"FEP_DIS", "DISPLAY", "DISPLAY AND PC", 0x000FFF40u},
                                      {"FEH_DIS", "DISPLAY", "DISPLAY AND PC", 0x000FFF80u}};
        for (GxtRename &text : s_texts)
            gxtRename(rdram, text);
        // Choosing the row (5 of the Display page, screen 5) sets both words
        // while the picture is being moved.
        if (vcsRead32(rdram, 0x00634B98u) == 5u && vcsRead32(rdram, 0x00634B9Cu) == 5u && vcsRead32(rdram, 0x00634BA0u) == 1u)
        {
            const uint32_t none = 0;
            std::memcpy(rdram + 0x00634BA0u, &none, 4);
            std::memcpy(rdram + 0x00634758u, &none, 4);
            pcOptionsOpen();
        }
    }
    void lcsMenuProcess(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        lcsPcOptionsFrame(rdram);
        if (g_lcsMenuMoveSound.exchange(false))
            lcsCallGuest(rdram, ctx, runtime, 0x002A2120u, (getRegU32(ctx, 29) - 0x400u) & ~0xFu, {0x003D99E0u, 0xC4u, 0u});
        g_lcsOrigMenuProcess(rdram, ctx, runtime);
    }

    constexpr uint32_t kVcsMapMenu = 0x0048F3D0u;
    constexpr uint32_t kVcsMapTargetHandle = 0x24u;
    std::atomic<int64_t> g_vcsMapDrawnAtMs{0};
    std::atomic<float> g_vcsMapMouseX{0.0f}, g_vcsMapMouseY{0.0f};
    std::atomic<float> g_vcsMapWheel{0.0f};
    std::atomic<uint32_t> g_vcsMapPage{0};
    PS2Runtime::RecompiledFunction g_vcsOrigMapUpdate = nullptr;
    PS2Runtime::RecompiledFunction g_vcsOrigMenuUpdate = nullptr;

    // The native menu manager owns the master page and the current child index.
    constexpr uint32_t kVcsFrontendManager = 0x00729480u;
    bool vcsMenuAddress(uint32_t address, uint32_t size)
    {
        return address >= 0x00100000u && address <= PS2_RAM_SIZE - size && (address & 3u) == 0;
    }

    uint32_t vcsMenuPage(const uint8_t *rdram, bool master)
    {
        if (master)
            return vcsRead32(rdram, kVcsFrontendManager);
        const uint32_t begin = vcsRead32(rdram, kVcsFrontendManager + 4u);
        const uint32_t end = vcsRead32(rdram, kVcsFrontendManager + 8u);
        const uint32_t offset = 4u * rdram[kVcsFrontendManager + 0x24u];
        if (!vcsMenuAddress(begin, offset + 4u) || end <= begin || offset >= end - begin)
            return 0;
        return vcsRead32(rdram, begin + offset);
    }

    bool vcsMenuWantsCapture()
    {
        return vcsPauseMenuOpen(g_vcsRdram.load(std::memory_order_acquire)) && !ps2RetryScreenIsOpen();
    }

    bool vcsMapOpen()
    {
        const uint8_t *rdram = g_vcsRdram.load(std::memory_order_acquire);
        const uint32_t mapPage = g_vcsMapPage.load();
        return mapPage != 0u && vcsMenuWantsCapture() && vcsRead32(rdram, kVcsFrontendManager + 0x28u) == 0u &&
               mapPage == vcsMenuPage(rdram, false) && lcsNowMs() - g_vcsMapDrawnAtMs.load() < 150;
    }

    struct VcsMenuPointer
    {
        float x = 0.0f, y = 0.0f;
        bool click = false;
        int wheel = 0;
        bool moved = false;
    };
    std::mutex g_vcsMenuPointerMutex;
    VcsMenuPointer g_vcsMenuPointer;

    // When the menu update last ran (vcsMenuUpdate), and when the save/load
    // UI last polled the card (vcsPrepareSaveCard). While the card UI runs
    // (the safehouse Save Game screens), guest calls from the menu update
    // broke its "Are you sure?" page (2026-12-05: the game thread jumped to
    // 0x2EB on hover); there, and wherever the update does not run, the
    // mouse drives the page with native pad presses only.
    std::atomic<int64_t> g_vcsMenuUpdateAtMs{0};
    std::atomic<int64_t> g_vcsCardUiAtMs{0};
    void vcsMenuPadFallback(const uint8_t *rdram, float x, float y, bool click);
    bool vcsMenuSmallPage(const uint8_t *rdram);

    bool vcsMenuMouseHook(float dx, float dy, bool click)
    {
        const uint8_t *rdram = g_vcsRdram.load(std::memory_order_acquire);
        static float x = 320.0f, y = 224.0f;
        if (!vcsMenuWantsCapture())
        {
            ps2PadSetMenuCursor(false, 0.0f, 0.0f);
            std::lock_guard lock(g_vcsMenuPointerMutex);
            g_vcsMenuPointer = {};
            return false;
        }

        const bool rightClick = IsMouseButtonPressed(MOUSE_BUTTON_RIGHT);
        const float wheel = GetMouseWheelMove();
        const bool master = vcsRead32(rdram, kVcsFrontendManager + 0x28u) != 0u;
        if (static const bool s_trace = std::getenv("PS2X_VCS_MENU_TRACE") != nullptr; s_trace && (click || rightClick))
            std::cerr << "[menu] mouse click at " << x << "," << y << " (before this motion) master " << master << std::endl;
        if (vcsMapOpen())
        {
            ps2PadSetMenuCursor(false, 0.0f, 0.0f);
            // The input hook emits 448-line units. VCS uses a 272-line display.
            constexpr float kMapUnits = 272.0f / 448.0f;
            g_vcsMapMouseX.fetch_add(dx * kMapUnits);
            g_vcsMapMouseY.fetch_add(dy * kMapUnits);
            g_vcsMapWheel.fetch_add(wheel);
            if (rightClick)
                ps2PadInjectPress(14, 4); // Cross: the legend on / off
            if (click)
                ps2PadInjectPress(15, 4); // native Target On/Off
            return true;
        }

        x = std::clamp(x + dx, 0.0f, 639.0f);
        y = std::clamp(y + dy, 0.0f, 447.0f);
        ps2PadSetMenuCursor(true, x, y);
        if (rightClick || (click && x < 100.0f && y >= 374.0f && y < 408.0f))
        {
            ps2PadInjectPress(12, 4); // native Back
            return true;
        }
        if (!master && (lcsNowMs() - g_vcsMenuUpdateAtMs.load() > 100 ||
                        (lcsNowMs() - g_vcsCardUiAtMs.load() < 400 && vcsMenuSmallPage(rdram))))
        {
            vcsMenuPadFallback(rdram, x * (480.0f / 640.0f), y * (272.0f / 448.0f), click);
            return true;
        }
        if (dx != 0.0f || dy != 0.0f || click || wheel != 0.0f)
        {
            std::lock_guard lock(g_vcsMenuPointerMutex);
            g_vcsMenuPointer.x = x * (480.0f / 640.0f);
            g_vcsMenuPointer.y = y * (272.0f / 448.0f);
            g_vcsMenuPointer.moved = true;
            g_vcsMenuPointer.click |= click;
            if (wheel != 0.0f)
                g_vcsMenuPointer.wheel = wheel > 0.0f ? 1 : -1;
        }
        return true;
    }

    enum class VcsMenuTrigger : uint32_t { Left, Right, Up, Down, Select, Back, Highlight };

    bool vcsMenuHasAction(const uint8_t *rdram, uint32_t item, VcsMenuTrigger trigger)
    {
        // The native item keeps one action vector per trigger at +0x6C.
        const uint32_t actions = item + 0x6Cu + 16u * static_cast<uint32_t>(trigger);
        return vcsRead32(rdram, actions + 4u) > vcsRead32(rdram, actions);
    }

    uint32_t vcsMenuItemAt(const uint8_t *rdram, uint32_t page, bool master, float x, float y)
    {
        if (!vcsMenuAddress(page, 0x40u))
            return 0;
        const uint32_t begin = vcsRead32(rdram, page + 0x2Cu);
        const uint32_t end = vcsRead32(rdram, page + 0x30u);
        if (end <= begin || end - begin > 256u || (end - begin) % 4u != 0u ||
            !vcsMenuAddress(begin, end - begin))
            return 0;
        uint32_t match = 0;
        float bestDistance = 100.0f;
        for (uint32_t entry = begin; entry < end; entry += 4u)
        {
            const uint32_t item = vcsRead32(rdram, entry);
            if (!vcsMenuAddress(item, 0xD4u) || vcsRead32(rdram, item + 0x24u) == 0u)
                continue;
            const bool selectable = vcsMenuHasAction(rdram, item, VcsMenuTrigger::Select);
            const bool adjusts = vcsMenuHasAction(rdram, item, VcsMenuTrigger::Left) ||
                                 vcsMenuHasAction(rdram, item, VcsMenuTrigger::Right);
            const bool hasHighlight = vcsMenuHasAction(rdram, item, VcsMenuTrigger::Highlight);
            if (!selectable && !adjusts && !hasHighlight)
                continue;
            const float left = static_cast<float>(static_cast<int32_t>(vcsRead32(rdram, item + 0x10u)));
            const float top = static_cast<float>(static_cast<int32_t>(vcsRead32(rdram, item + 0x14u)));
            const float width = static_cast<float>(vcsRead32(rdram, item + 0x18u));
            // Tab rectangles in the original layout overlap. Use their text
            // positions. Setting labels extend to the left of their values.
            const bool slot = !master && hasHighlight && left < 100.0f && width >= 300.0f;
            const float x0 = master ? left - 3.0f : adjusts ? left - 150.0f : left;
            const float x1 = master ? left + (left == 146.0f ? 69.0f : left == 295.0f ? 78.0f : 51.0f) : left + width;
            const float centerY = slot ? top + 8.0f : top + 7.0f;
            const float toleranceY = slot ? 9.0f : 10.0f;
            const float distance = std::fabs(y - centerY);
            if (x >= x0 && x <= x1 && distance <= toleranceY && distance < bestDistance)
            {
                match = item;
                bestDistance = distance;
            }
        }
        return match;
    }

    // Without the menu update (window thread, reads only): the native pad
    // moves the highlight to the item under the cursor (Up / Down in the
    // page's item order, one press at a time) and a click presses Cross once
    // the clicked item is highlighted.
    void vcsMenuPadFallback(const uint8_t *rdram, float x, float y, bool click)
    {
        static int64_t s_nextPress = 0, s_clickUntil = 0;
        static uint32_t s_clickItem = 0;
        const int64_t now = lcsNowMs();
        const uint32_t page = vcsMenuPage(rdram, false);
        if (!vcsMenuAddress(page, 0x40u))
            return;
        const uint32_t hovered = vcsMenuItemAt(rdram, page, false, x, y);
        if (click && hovered != 0u)
        {
            s_clickItem = hovered;
            s_clickUntil = now + 2500; // a long list: one press per step
        }
        const uint32_t target = now < s_clickUntil ? s_clickItem : hovered;
        if (target == 0u || now < s_nextPress)
            return;
        const uint32_t selected = vcsRead32(rdram, page + 0x3Cu);
        if (static const bool s_trace = std::getenv("PS2X_VCS_MENU_TRACE") != nullptr;
            s_trace && (selected != target || now < s_clickUntil))
            std::cerr << "[menu] pad fallback page 0x" << std::hex << page << " selected 0x" << selected << " target 0x"
                      << target << std::dec << (now < s_clickUntil ? " (click)" : "") << std::endl;
        if (selected != target)
        {
            const uint32_t begin = vcsRead32(rdram, page + 0x2Cu);
            const uint32_t end = vcsRead32(rdram, page + 0x30u);
            if (end <= begin || end - begin > 256u || !vcsMenuAddress(begin, end - begin))
                return;
            int selectedAt = -1, targetAt = -1;
            for (uint32_t entry = begin, i = 0; entry < end; entry += 4u, ++i)
            {
                const uint32_t item = vcsRead32(rdram, entry);
                if (item == selected)
                    selectedAt = static_cast<int>(i);
                if (item == target)
                    targetAt = static_cast<int>(i);
            }
            if (selectedAt < 0 || targetAt < 0)
                return;
            ps2PadInjectPress(targetAt > selectedAt ? 6 : 4, 3); // native Down / Up
            s_nextPress = now + 100;
            return;
        }
        if (now < s_clickUntil)
        {
            ps2PadInjectPress(14, 4); // native Cross
            s_clickUntil = 0;
            s_nextPress = now + 250;
        }
    }

    // A question page (two choices, like "Are you sure?"): under the card UI
    // only these need the pad (the slot lists highlight directly, at once).
    bool vcsMenuSmallPage(const uint8_t *rdram)
    {
        const uint32_t page = vcsMenuPage(rdram, false);
        if (!vcsMenuAddress(page, 0x40u))
            return false;
        const uint32_t begin = vcsRead32(rdram, page + 0x2Cu);
        const uint32_t end = vcsRead32(rdram, page + 0x30u);
        if (end <= begin || end - begin > 256u || !vcsMenuAddress(begin, end - begin))
            return false;
        int choices = 0;
        for (uint32_t entry = begin; entry < end; entry += 4u)
        {
            const uint32_t item = vcsRead32(rdram, entry);
            if (vcsMenuAddress(item, 0xD4u) && vcsMenuHasAction(rdram, item, VcsMenuTrigger::Select))
                ++choices;
        }
        return choices <= 2;
    }

    void vcsMenuTrigger(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sp,
                        uint32_t item, VcsMenuTrigger event)
    {
        if (!vcsMenuAddress(item, 0xD4u) || !vcsMenuHasAction(rdram, item, event))
            return;
        const uint32_t vtable = vcsRead32(rdram, item + 0x28u);
        if (vcsMenuAddress(vtable, 0x40u))
            lcsCallGuest(rdram, ctx, runtime, vcsRead32(rdram, vtable + 0x3Cu), sp,
                         {item, static_cast<uint32_t>(event)});
    }

    bool vcsMenuHighlight(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sp,
                          uint32_t page, uint32_t item)
    {
        if (vcsRead32(rdram, page + 0x3Cu) == item)
            return true;
        // The item's first member is its native name object (no allocation).
        if (lcsCallGuest(rdram, ctx, runtime, 0x003CE1F8u, sp, {page, item}) == 0u)
            return false;
        vcsMenuTrigger(rdram, ctx, runtime, sp, item, VcsMenuTrigger::Highlight);
        return true;
    }

    // The highlight moved by the mouse, with the sound the keys make.
    bool vcsMenuMouseHighlight(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sp,
                               uint32_t page, uint32_t item)
    {
        const bool moves = vcsRead32(rdram, page + 0x3Cu) != item;
        if (!vcsMenuHighlight(rdram, ctx, runtime, sp, page, item))
            return false;
        if (moves)
            lcsCallGuest(rdram, ctx, runtime, 0x002FA808u, sp, {0x00520D60u, 0xC5u, 0u});
        return true;
    }

    // The row's Select moves the page's selection to the item that moves the
    // picture, "screen_pos_MA" (the row itself is "screen_pos_MI").
    void vcsPcOptionsFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sp)
    {
        if (!vcsPauseMenuOpen(rdram))
            return;
        // (No "&": the title font has none.)
        static GxtRename s_texts[] = {{"FEP_POS", "SCREEN POSITION", "PC OPTIONS", 0x000FFF00u},
                                      {"FEB_DIS", "Display", "Display and PC", 0x000FFF40u}};
        for (GxtRename &text : s_texts)
            gxtRename(rdram, text);
        const uint32_t page = vcsMenuPage(rdram, false);
        const auto named = [&](uint32_t item, const char *name)
        {
            const uint32_t text = vcsMenuAddress(item, 0xD4u) ? vcsRead32(rdram, item) : 0u;
            return text >= 0x00100000u && text < PS2_RAM_SIZE - 16u && std::memcmp(rdram + text, name, 14u) == 0;
        };
        if (!vcsMenuAddress(page, 0x40u) || !named(vcsRead32(rdram, page + 0x3Cu), "screen_pos_MA"))
            return;
        const uint32_t begin = vcsRead32(rdram, page + 0x2Cu), end = vcsRead32(rdram, page + 0x30u);
        if (end <= begin || end - begin > 256u || !vcsMenuAddress(begin, end - begin))
            return;
        for (uint32_t entry = begin; entry < end; entry += 4u)
            if (const uint32_t item = vcsRead32(rdram, entry); named(item, "screen_pos_MI"))
            {
                if (vcsMenuHighlight(rdram, ctx, runtime, sp, page, item))
                    pcOptionsOpen();
                return;
            }
    }

    void vcsMenuUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_vcsMenuUpdateAtMs.store(lcsNowMs());
        VcsMenuPointer pointer;
        {
            std::lock_guard lock(g_vcsMenuPointerMutex);
            pointer = std::exchange(g_vcsMenuPointer, {});
        }
        // Let native pad navigation finish before processing a mouse action.
        const uint32_t manager = getRegU32(ctx, 4);
        const uint32_t sp = (getRegU32(ctx, 29) - 0x400u) & ~0xFu;
        g_vcsOrigMenuUpdate(rdram, ctx, runtime);
        if (manager == kVcsFrontendManager)
            vcsPcOptionsFrame(rdram, ctx, runtime, sp);
        // PS2X_VCS_MENU_TRACE=1: each mouse action against the native menu.
        static const bool s_trace = std::getenv("PS2X_VCS_MENU_TRACE") != nullptr;
        if (s_trace && pointer.moved && (pointer.click || pointer.wheel != 0))
        {
            const bool m = vcsRead32(rdram, kVcsFrontendManager + 0x28u) != 0u;
            const uint32_t pg = vcsMenuPage(rdram, m);
            std::cerr << "[menu] at " << pointer.x << "," << pointer.y << " manager 0x" << std::hex << manager
                      << " master " << m << " page 0x" << pg << " item 0x" << vcsMenuItemAt(rdram, pg, m, pointer.x, pointer.y)
                      << " busy 0x" << vcsRead32(rdram, kVcsFrontendManager + 0x68u) << std::dec << " paused "
                      << vcsPauseMenuOpen(rdram) << std::endl;
        }
        if (!pointer.moved || manager != kVcsFrontendManager || !vcsPauseMenuOpen(rdram) ||
            ps2RetryScreenIsOpen() || vcsRead32(rdram, manager + 0x68u) != 0u)
            return;

        const bool master = vcsRead32(rdram, manager + 0x28u) != 0u;
        uint32_t page = vcsMenuPage(rdram, master);
        if (!vcsMenuAddress(page, 0x40u))
            return;

        uint32_t item = vcsMenuItemAt(rdram, page, master, pointer.x, pointer.y);
        if (master)
        {
            if (item != 0u)
            {
                if (!vcsMenuMouseHighlight(rdram, ctx, runtime, sp, page, item))
                    return;
                const uint32_t activePage = vcsMenuPage(rdram, false);
                if (pointer.click && vcsRead32(rdram, manager + 0x28u) != 0u)
                {
                    // Into the page, where moving up leaves the tabs alone.
                    vcsMenuTrigger(rdram, ctx, runtime, sp, item, VcsMenuTrigger::Select);
                    return;
                }
                if (!pointer.click || vcsRead32(rdram, manager + 0x28u) != 0u || activePage == page)
                    return;
                uint32_t pageItem = vcsMenuItemAt(rdram, activePage, false, pointer.x, pointer.y);
                if (pageItem != 0u)
                {
                    if (vcsMenuMouseHighlight(rdram, ctx, runtime, sp, activePage, pageItem))
                        vcsMenuTrigger(rdram, ctx, runtime, sp, pageItem, VcsMenuTrigger::Select);
                }
                else
                    vcsMenuTrigger(rdram, ctx, runtime, sp, item, VcsMenuTrigger::Select);
                return;
            }
            if (pointer.y >= 219.0f || !pointer.click)
                return;
            const uint32_t activePage = vcsMenuPage(rdram, false);
            item = vcsMenuItemAt(rdram, activePage, false, pointer.x, pointer.y);
            vcsMenuTrigger(rdram, ctx, runtime, sp, vcsRead32(rdram, page + 0x3Cu), VcsMenuTrigger::Select);
            if (item == 0u || vcsRead32(rdram, manager + 0x28u) != 0u || activePage != vcsMenuPage(rdram, false))
                return;
            page = activePage;
        }

        if (item == 0u || !vcsMenuMouseHighlight(rdram, ctx, runtime, sp, page, item))
            return;
        if (pointer.click)
        {
            // Select is the native Cross on the highlighted item: some pages
            // (the safehouse Save Game screen and its slot list) act on the
            // pad in their own update and ignore the item's Select action.
            if (vcsMenuHasAction(rdram, item, VcsMenuTrigger::Select))
                ps2PadInjectPress(14, 4);
            else
                vcsMenuTrigger(rdram, ctx, runtime, sp, item, VcsMenuTrigger::Right);
        }
        else if (pointer.wheel != 0)
        {
            const auto event = pointer.wheel > 0 ? VcsMenuTrigger::Right : VcsMenuTrigger::Left;
            vcsMenuTrigger(rdram, ctx, runtime, sp, item, event);
        }
    }

    void vcsMapUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        struct MapView
        {
            float originX, originY;
            uint32_t entryTime;
            float scale, cursorX, cursorY, panStep, zoomStep, minScale, maxScale;
        };
        static_assert(sizeof(MapView) == 0x28);
        constexpr uint32_t kViewOffset = 0xE4u;
        const uint32_t page = getRegU32(ctx, 4);
        const int64_t now = lcsNowMs();
        const int64_t last = g_vcsMapDrawnAtMs.exchange(vcsPauseMenuOpen(rdram) ? now : 0);
        const uint32_t sp = (getRegU32(ctx, 29) - 0x400u) & ~0xFu;
        const bool focused = vcsPauseMenuOpen(rdram) && page >= 0x00100000u &&
                             page <= PS2_RAM_SIZE - kViewOffset - sizeof(MapView) &&
                             lcsCallGuest(rdram, ctx, runtime, 0x004109A0u, sp, {page}) != 0u;
        // 0x4109A0 identifies the focused page through its selected item.
        if (focused)
            g_vcsMapPage.store(vcsMenuPage(rdram, false));
        const float dx = g_vcsMapMouseX.exchange(0.0f), dy = g_vcsMapMouseY.exchange(0.0f);
        const float wheel = g_vcsMapWheel.exchange(0.0f);
        static float zoomGoal = 0.0f;
        static float lastScale = 0.0f;
        if (!focused || now - last >= 150)
            zoomGoal = 0.0f;
        if (focused)
        {
            MapView view{};
            std::memcpy(&view, rdram + page + kViewOffset, sizeof(view));
            const float halfWidth = static_cast<float>(vcsRead32(rdram, page + 0x18u)) * 0.5f;
            const float halfHeight = static_cast<float>(vcsRead32(rdram, page + 0x1Cu)) * 0.5f;
            // Let the native opening animation finish before applying input.
            const uint32_t gameTime = vcsRead32(rdram, 0x00488280u);
            if ((view.entryTime == 0u || gameTime - view.entryTime >= 1200u) && std::isfinite(view.scale) && view.minScale > 0.0f &&
                view.minScale <= view.maxScale && view.scale >= view.minScale && view.scale <= view.maxScale &&
                halfWidth > 24.0f && halfHeight > 24.0f)
            {
                if (std::isfinite(dx) && std::isfinite(dy))
                {
                    view.cursorX = std::clamp(view.cursorX + dx, 16.0f - halfWidth, halfWidth - 16.0f);
                    view.cursorY = std::clamp(view.cursorY + dy, 16.0f - halfHeight, halfHeight - 16.0f);
                }
                if (view.scale != lastScale || zoomGoal == 0.0f)
                    zoomGoal = view.scale;
                if (std::isfinite(wheel) && wheel != 0.0f)
                    zoomGoal = std::clamp(zoomGoal * std::pow(1.15f, std::clamp(wheel, -8.0f, 8.0f)),
                                          view.minScale, view.maxScale);
                const float dt = static_cast<float>(std::clamp<int64_t>(now - last, 1, 50)) * 0.001f;
                const float next = std::fabs(zoomGoal - view.scale) < 0.15f ? zoomGoal :
                                   std::lerp(view.scale, zoomGoal, 1.0f - std::exp(-18.0f * dt));
                const float anchorX = halfWidth + view.cursorX;
                const float anchorY = halfHeight + view.cursorY;
                const float ratio = next / view.scale;
                view.originX = anchorX + (view.originX - anchorX) * ratio;
                view.originY = anchorY + (view.originY - anchorY) * ratio;
                view.scale = next;
                // Near an edge, pan the map underneath the stationary crosshair.
                const auto edge = [](float cursor, float half)
                {
                    return std::copysign(std::clamp((std::fabs(cursor) - (half - 36.0f)) / 20.0f, 0.0f, 1.0f), cursor);
                };
                view.originX = std::clamp(view.originX - edge(view.cursorX, halfWidth) * 180.0f * dt,
                                          anchorX - next, anchorX + next);
                view.originY = std::clamp(view.originY - edge(view.cursorY, halfHeight) * 180.0f * dt,
                                          anchorY - next, anchorY + next);
                std::memcpy(rdram + page + kViewOffset, &view, sizeof(view));
                lastScale = next;
            }
        }
        g_vcsOrigMapUpdate(rdram, ctx, runtime);
        // The map scroll speed setting (as LCS, lcsMapFrame): the game's own
        // key / stick movement since the last frame - the crosshair, and the
        // map under it at the edge - multiplied. Only while a direction is
        // held and the zoom is unchanged (zooming moves the origin too).
        static MapView s_prev{};
        static int64_t s_prevAt = 0;
        if (!focused)
        {
            s_prevAt = 0;
            return;
        }
        MapView now_{};
        std::memcpy(&now_, rdram + page + kViewOffset, sizeof(now_));
        const float speed = std::clamp(ps2HostSettings().mapScrollSpeed, 1.0f, 8.0f);
        const float halfWidth = static_cast<float>(vcsRead32(rdram, page + 0x18u)) * 0.5f;
        const float halfHeight = static_cast<float>(vcsRead32(rdram, page + 0x1Cu)) * 0.5f;
        if (static const bool s_t = std::getenv("PS2X_MAP_SCROLL_TRACE") != nullptr; s_t && ps2PadDirectionHeld())
            std::cerr << "[map scroll] speed " << speed << " prevAge " << (now - s_prevAt) << " scale " << s_prev.scale << "->"
                      << now_.scale << " cursor " << s_prev.cursorX << "->" << now_.cursorX << " origin " << s_prev.originX
                      << "->" << now_.originX << std::endl;
        if (speed > 1.0f && ps2PadDirectionHeld() && s_prevAt != 0 && now - s_prevAt < 200 &&
            now_.scale == s_prev.scale && std::isfinite(now_.scale) && halfWidth > 24.0f && halfHeight > 24.0f)
        {
            const auto boost = [speed](float value, float was)
            {
                const float step = value - was;
                return std::isfinite(step) && std::fabs(step) < 30.0f ? value + step * (speed - 1.0f) : value;
            };
            now_.cursorX = std::clamp(boost(now_.cursorX, s_prev.cursorX), 16.0f - halfWidth, halfWidth - 16.0f);
            now_.cursorY = std::clamp(boost(now_.cursorY, s_prev.cursorY), 16.0f - halfHeight, halfHeight - 16.0f);
            const float anchorX = halfWidth + now_.cursorX, anchorY = halfHeight + now_.cursorY;
            now_.originX = std::clamp(boost(now_.originX, s_prev.originX), anchorX - now_.scale, anchorX + now_.scale);
            now_.originY = std::clamp(boost(now_.originY, s_prev.originY), anchorY - now_.scale, anchorY + now_.scale);
            std::memcpy(rdram + page + kViewOffset, &now_, sizeof(now_));
        }
        s_prev = now_;
        s_prevAt = now;
    }

    void vcsClearReachedMapTarget(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t radar)
    {
        if (!ps2HostSettings().mapTargetAutoClear || vcsPauseMenuOpen(rdram) || vcsInCutscene(rdram) ||
            radar != vcsRead32(rdram, 0x0048F548u) || radar < 0x00100000u || radar > PS2_RAM_SIZE - 0x1090u)
            return;
        const uint32_t menu = vcsRead32(rdram, kVcsMapMenu);
        if (menu < 0x00100000u || menu > PS2_RAM_SIZE - 0x28u)
            return;
        const uint32_t handle = vcsRead32(rdram, menu + kVcsMapTargetHandle);
        const uint32_t index = handle & 0xFFFFu;
        if (handle == 0u || index >= 75u)
            return;
        const uint32_t blip = radar + 0x280u + index * 0x30u;
        uint16_t generation;
        std::memcpy(&generation, rdram + blip + 0x2Au, sizeof(generation));
        if (generation != handle >> 16 || rdram[blip + 0x29u] != 0x10u ||
            (rdram[blip + 0x20u] & 5u) != 4u || vcsRead32(rdram, blip + 4u) != 4u)
            return;
        if (vcsPlayerPed(rdram) == 0u)
            return;
        const uint32_t sp = (getRegU32(ctx, 29) - 0x400u) & ~0xFu;
        // Native player entity: the occupied vehicle, or the ped on foot.
        const uint32_t playerEntity = lcsCallGuest(rdram, ctx, runtime, 0x0024A350u, sp, {});
        if (playerEntity < 0x00100000u || playerEntity > PS2_RAM_SIZE - 0x38u)
            return;
        float player[2], target[2];
        std::memcpy(player, rdram + playerEntity + 0x30u, sizeof(player));
        std::memcpy(target, rdram + blip + 0x10u, sizeof(target));
        if (!(std::hypot(player[0] - target[0], player[1] - target[1]) < 15.0f))
            return;
        lcsCallGuest(rdram, ctx, runtime, 0x001153B0u, sp, {radar, handle});
        if ((rdram[blip + 0x20u] & 4u) == 0u)
        {
            const uint32_t cleared = 0u;
            std::memcpy(rdram + menu + kVcsMapTargetHandle, &cleared, sizeof(cleared));
            std::cerr << "[gps] VCS map target reached: cleared" << std::endl;
        }
    }

    // Both routes each radar frame, merged into one overlay: the mission line
    // (its colour) and the map-target line (points2, color2); the host draws
    // them side by side where they share the road.
    void lcsRadarDrawGps(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // VCS: the radar draw (0x113418) is a method; $a0 is the radar
        // object.
        const uint32_t radarObj = getRegU32(ctx, 4), returnTo = getRegU32(ctx, 31);
        if (std::getenv("PS2X_GPS_LOG"))
        {
            static std::unordered_set<uint32_t> s_seen;
            if (s_seen.size() < 8u && s_seen.insert(returnTo).second)
                std::cerr << "[gps] radar draw called, returns to 0x" << std::hex << returnTo << ", $a0 0x" << radarObj
                          << std::dec << std::endl;
        }
        g_lcsOrigRadarDraw(rdram, ctx, runtime);
        if (g_gps->vcs)
            vcsClearReachedMapTarget(rdram, ctx, runtime, radarObj);
        else if (rdram[0x00634760u] != 0u)
            lcsMapFrame(rdram);
        // The map target clears itself on arrival (newer GTAs): the pause
        // map's own clear - while "a target is placed" ($gp+0x1CD8 =
        // 0x3D8BC8), ClearBlip (0x119408) its blip handle ($gp+0x1CDC) and
        // drop the flag, as the map's Target button does. Not on the pause map.
        if (!g_gps->vcs && rdram[0x00634760u] == 0u && rdram[0x003D8BC8u] != 0u && ps2HostSettings().mapTargetAutoClear)
        {
            const uint8_t *e = nullptr;
            for (int i = 0; i < 75 && e == nullptr; ++i)
            {
                const uint8_t *b = rdram + 0x003F6360u + static_cast<uint32_t>(i) * 0x50u;
                int16_t sprite = 0;
                std::memcpy(&sprite, b + 0x40, 2);
                if (b[0x33] != 0u && sprite == 0x31)
                    e = b;
            }
            const uint32_t sp = (getRegU32(ctx, 29) - 0x400u) & ~0xFu;
            const uint32_t playerPos = e != nullptr ? lcsCallGuest(rdram, ctx, runtime, 0x00107408u, sp, {}) : 0u;
            if (e != nullptr && playerPos != 0u && playerPos + 12u <= PS2_RAM_SIZE)
            {
                float t[3], p[3];
                std::memcpy(t, e + 0xC, 12);
                std::memcpy(p, rdram + playerPos, 12);
                if (std::isfinite(p[0]) && std::hypot(t[0] - p[0], t[1] - p[1]) < 15.0f)
                {
                    lcsCallGuest(rdram, ctx, runtime, 0x00119408u, sp, {vcsRead32(rdram, 0x003D8BCCu)});
                    rdram[0x003D8BC8u] = 0u;
                    std::cerr << "[gps] map target reached: cleared" << std::endl;
                }
            }
        }
        g_gpsRouteFresh[0] = g_gpsRouteFresh[1] = false;
        lcsGpsRoute(rdram, ctx, runtime, g_lcsGps, false, radarObj);
        lcsGpsRoute(rdram, ctx, runtime, g_lcsGpsTarget, true, radarObj);
        if (!g_gpsRouteFresh[0] && !g_gpsRouteFresh[1])
            return; // neither changed: the HUD hook keeps the previous line
        GpsOverlay merged = g_gpsRouteOut[0];
        merged.points2 = g_gpsRouteOut[1].points;
        if (merged.points.empty() && !merged.points2.empty())
            std::copy(g_gpsRouteOut[1].circle, g_gpsRouteOut[1].circle + 3, merged.circle);
        gpsApplyColours(merged);
        lcsPublishGps(std::move(merged));
    }

    // ---- 60 fps (opt-in, PS2X_LCS_60FPS=1) ---------------------------------
    //
    // LCS paces its main loop on a VBlank counter ($gp+0x8E4) that only its
    // interrupt handler at 0x002D92B0 advances, and only when that handler is
    // entered for cause 2 (VBlank start): `bne a0, 2` at 0x002D92C4 skips the
    // counter and the eight per-VBlank callbacks for any other cause. The game
    // waits for two counts per frame, hence 30 pictures a second. This is the
    // recompiled form of PCSX2's "60 FPS" patch for this disc (asasega,
    // pcsx2_patches SLUS-21423_7EA439F5: 0x002D92C4 14820017 -> 00000000):
    // every entry is treated as cause 2, so VBlank end counts too.
    PS2Runtime::RecompiledFunction g_lcsOrigVBlankCounter = nullptr;

    // The world's drawing loops (cWorldStream, 0x2007B0) walk a sector's pieces,
    // 0x50 bytes each, until the pointer equals the end of the pass. When the two
    // do not belong together the loop runs through all of memory and its display
    // list over the game's data. Seen a few times (cause unknown): end the pass.
    PS2Runtime::RecompiledFunction g_lcsOrigSphereSeen = nullptr;
    void lcsSphereSeen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t from = getRegU32(ctx, 31);
        if (from >= 0x002007B0u && from < 0x00203250u)
        {
            const auto astray = [](uint32_t at, uint32_t end)
            { return at >= end || (end - at) % 0x50u != 0u || end - at > 0x50u * 8192u; };
            const uint32_t at = getRegU32(ctx, 17), end = getRegU32(ctx, 21);
            const bool two = from < 0x00202600u; // these loops merge two sectors' lists: s2 to s4, too
            const uint32_t at2 = getRegU32(ctx, 18), end2 = getRegU32(ctx, 20);
            const bool bad = at != end && astray(at, end), bad2 = two && at2 != end2 && astray(at2, end2);
            if (bad || bad2)
            {
                static uint32_t s_said = 0u;
                if (s_said++ < 8u)
                {
                    const uint32_t world = getRegU32(ctx, 19);
                    std::fprintf(stderr, "[world] list astray at %x: s1 %x s5 %x, s2 %x s4 %x, world %x:", from, at, end, at2, end2, world);
                    for (uint32_t off = 0x14u; off < 0x90u && world < PS2_RAM_SIZE - 0x100u; off += 4u)
                        std::fprintf(stderr, " %x", vcsRead32(rdram, world + off));
                    for (uint32_t off : {0x24u, 0x54u})
                        if (const uint32_t res = world < PS2_RAM_SIZE - 0x100u ? vcsRead32(rdram, world + off) : 0u; res != 0u && res < PS2_RAM_SIZE - 0x100u)
                            if (const uint32_t table = vcsRead32(rdram, res); table != 0u && table < PS2_RAM_SIZE - 0x100u)
                            {
                                std::fprintf(stderr, "\n[world] +%x resource %x table %x:", off, res, table);
                                for (uint32_t k = 0; k < 14u; ++k)
                                    std::fprintf(stderr, " %x", vcsRead32(rdram, table + 4u * k));
                            }
                    std::fprintf(stderr, "\n");
                    if (std::getenv("PS2X_TIMER_STATE") != nullptr && s_said == 1u)
                        if (FILE *file = std::fopen("ram_astray.bin", "wb"))
                        {
                            std::fwrite(rdram, 1, PS2_GUEST_RAM_SIZE, file);
                            std::fclose(file);
                        }
                }
                if (bad)
                    SET_GPR_U32(ctx, 17, end - 0x50u);
                if (bad2)
                    SET_GPR_U32(ctx, 18, end2 - 0x50u);
                SET_GPR_U32(ctx, 2, 0u);
                ctx->pc = from;
                return;
            }
        }
        g_lcsOrigSphereSeen(rdram, ctx, runtime);
    }

    void lcsVBlankCounter60(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool s_trace = std::getenv("PS2X_LCS_60FPS_TRACE") != nullptr;
        static uint32_t s_calls = 0, s_cause[4] = {};
        const uint32_t cause = getRegU32(ctx, 4);
        ++s_cause[std::min<uint32_t>(cause, 3u)];
        if (s_trace && ++s_calls % 600u == 0u)
            std::cerr << "[lcs:60fps] handler calls=" << s_calls << " cause0/1=" << s_cause[0] + s_cause[1]
                      << " cause2=" << s_cause[2] << " cause3+=" << s_cause[3] << std::endl;
        // The setting is read on every call, so the menu toggle is live;
        // PS2X_LCS_60FPS=0/1 forces it.
        static const char *s_env = std::getenv("PS2X_LCS_60FPS") ? std::getenv("PS2X_LCS_60FPS") : std::getenv("PS2X_60FPS");
        if (s_env != nullptr ? std::atoi(s_env) != 0 : ps2HostSettings().fps60)
            SET_GPR_U32(ctx, 4, 2u);
        g_lcsOrigVBlankCounter(rdram, ctx, runtime);
    }

    // PS2X_TRACE_CALLERS=0xADDR[,0xADDR...]: count and report the return
    // addresses of calls into those guest functions, per 600 guest fields. Used
    // to find the once-per-frame caller of an engine function: RwFrameUpdateObjects
    // (0x00207810) is called from CCamera::Process right after it copies
    // TheCamera's matrix into the RenderWare camera's frame, and the RenderWare
    // camera setters are called once per frame by the game's camera code.
    constexpr int kLcsTraceMax = 4;
    PS2Runtime::RecompiledFunction g_lcsTraceOrig[kLcsTraceMax]{};
    uint32_t g_lcsTraceAddr[kLcsTraceMax]{};
    std::map<uint32_t, uint64_t> g_lcsTraceCounts[kLcsTraceMax];
    int g_lcsTraceUsed = 0;
    uint64_t g_lcsTraceLastTick = 0;

    void lcsReportTraceCounts(PS2Runtime *runtime)
    {
        const uint64_t tick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
        if (tick < g_lcsTraceLastTick + 600u)
            return;
        g_lcsTraceLastTick = tick;
        for (int i = 0; i < g_lcsTraceUsed; ++i)
        {
            std::ostringstream out;
            out << "[trace:callers] tick=" << tick << " fn=0x" << std::hex << g_lcsTraceAddr[i] << std::dec;
            for (const auto &[ra, count] : g_lcsTraceCounts[i])
                out << " 0x" << std::hex << ra << std::dec << "=" << count;
            std::cerr << out.str() << std::endl;
            g_lcsTraceCounts[i].clear();
        }
    }

    template <int N>
    void lcsTraceWrapper(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = getRegU32(ctx, 31);
        ++g_lcsTraceCounts[N][ra];
        // PS2X_TRACE_ARGS=1: log the first calls' arguments too (the camera
        // functions take the CCam in a0 and the look/other inputs in a1..a3
        // and f12..f15).
        static const bool s_args = std::getenv("PS2X_TRACE_ARGS") != nullptr;
        static const uint64_t s_argsFrom = []()
        {
            const char *env = std::getenv("PS2X_TRACE_ARGS_FROM");
            return env ? std::strtoull(env, nullptr, 0) : 0ull;
        }();
        static int s_logged[kLcsTraceMax] = {};
        if (s_args && s_logged[N] < 24 &&
            runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed) >= s_argsFrom)
        {
            ++s_logged[N];
            std::ostringstream out;
            out << "[trace:args] fn=0x" << std::hex << g_lcsTraceAddr[N] << " ra=0x" << ra << std::dec
                << " a0=0x" << std::hex << getRegU32(ctx, 4) << " a1=0x" << getRegU32(ctx, 5)
                << " a2=0x" << getRegU32(ctx, 6) << " a3=0x" << getRegU32(ctx, 7)
                << std::dec << " f12=" << ctx->f[12] << " f13=" << ctx->f[13] << " f14=" << ctx->f[14];
            std::cerr << out.str() << std::endl;
        }
        lcsReportTraceCounts(runtime);
        g_lcsTraceOrig[N](rdram, ctx, runtime);
    }

    void lcsInstallCallerTrace(PS2Runtime &runtime)
    {
        const char *env = std::getenv("PS2X_TRACE_CALLERS");
        if (!env)
            return;
        static const auto wrappers = []()
        {
            return std::array<PS2Runtime::RecompiledFunction, kLcsTraceMax>{
                &lcsTraceWrapper<0>, &lcsTraceWrapper<1>, &lcsTraceWrapper<2>, &lcsTraceWrapper<3>};
        }();
        const char *cursor = env;
        while (*cursor && g_lcsTraceUsed < kLcsTraceMax)
        {
            char *end = nullptr;
            const uint32_t addr = static_cast<uint32_t>(std::strtoul(cursor, &end, 0));
            if (end == cursor)
                break;
            if (PS2Runtime::RecompiledFunction orig = runtime.lookupFunction(addr))
            {
                const int slot = g_lcsTraceUsed++;
                g_lcsTraceOrig[slot] = orig;
                g_lcsTraceAddr[slot] = addr;
                runtime.replaceFunction(addr, wrappers[slot]);
            }
            cursor = (*end == ',') ? end + 1 : end;
        }
    }

    // LCS tests the player, peds and cars against every triangle of the collision
    // models around them, one after the other (the loop at 0x0026EF50 of 0x0026E8C0,
    // the hottest code of the game): fetch three corners and a plane, run a VU0
    // program that nearly always says "does not touch". Called after such a "no":
    // moves the loop past the triangles that follow and are a clear "no" too, by the
    // test of vu0SphereMissesTriangle in integers. Each pass overwrites what the one
    // before left in registers and on the stack, so with the last triangle always
    // left to the game the loop ends exactly as if it had done them all.
    //   $s0 index  $t5 triangle (three offsets of corners from $s6, 8 bytes)
    //   $s7 model: +0x34 count, +0x54 planes ($s2 bytes each, 10)
    // PS2X_COLLISION_SKIP=0: off; =check: run the skipped tests and report a "yes".
    void lcsSkipMissedTriangles(const uint8_t *rdram, R5900Context *ctx, PS2Runtime &runtime)
    {
        static const int s_mode = []()
        {
            const char *env = std::getenv("PS2X_COLLISION_SKIP");
            return env == nullptr ? 1 : std::strcmp(env, "check") == 0 ? 2 : std::atoi(env);
        }();
        const uint32_t model = getRegU32(ctx, 23), triangle = getRegU32(ctx, 13), corners = getRegU32(ctx, 22);
        const int32_t index = static_cast<int32_t>(getRegU32(ctx, 16));
        const uint32_t stride = getRegU32(ctx, 18);
        if (s_mode == 0 || model >= PS2_RAM_SIZE - 0x100u || index < 0 || stride < 8u || stride > 64u)
            return;
        int16_t count = 0;
        std::memcpy(&count, rdram + model + 0x34u, sizeof(count));
        const int32_t candidates = count - 2 - index; // from the next one to the last but one
        if (candidates <= 0)
            return;
        const uint32_t planes = vcsRead32(rdram, model + 0x54u) + (static_cast<uint32_t>(index) + 1u) * stride;
        const uint32_t bytes = static_cast<uint32_t>(candidates) * stride + 16u;
        if (triangle >= PS2_RAM_SIZE - bytes || planes >= PS2_RAM_SIZE - bytes || corners >= PS2_RAM_SIZE - 0x10010u)
            return;

        constexpr float kMargin = 0.02f;
        const __m128 sphere = ctx->vu0_vf[12];
        alignas(16) float c[4];
        _mm_store_ps(c, sphere);
        if (!(std::fabs(c[0]) < 4096.0f && std::fabs(c[1]) < 4096.0f && std::fabs(c[2]) < 4096.0f && c[3] >= 0.0f && c[3] < 4096.0f))
            return;
        const float reach = c[3] + kMargin;
        // The sphere's box in the corners' units, rounded outwards.
        const __m128 unit = _mm_set1_ps(128.0f), r = _mm_set1_ps(reach);
        const __m128i low = _mm_cvttps_epi32(_mm_floor_ps(_mm_mul_ps(_mm_sub_ps(sphere, r), unit)));
        const __m128i high = _mm_cvttps_epi32(_mm_ceil_ps(_mm_mul_ps(_mm_add_ps(sphere, r), unit)));
        const __m128i boxLow = _mm_packs_epi32(low, low), boxHigh = _mm_packs_epi32(high, high);
        const __m128 plane = _mm_set_ps(-0.0078125f, c[2] * 0.00024413999f, c[1] * 0.00024413999f, c[0] * 0.00024413999f);
        const auto eight = [](const uint8_t *p) { return _mm_loadl_epi64(reinterpret_cast<const __m128i *>(p)); };

        int32_t skipped = 0;
        for (const uint8_t *t = rdram + triangle + 8u, *p = rdram + planes, *v = rdram + corners; skipped < candidates;
             ++skipped, t += 8, p += stride)
        {
            uint16_t at[3];
            std::memcpy(at, t, sizeof(at));
            const __m128i a = eight(v + at[0]), b = eight(v + at[1]), d = eight(v + at[2]);
            const __m128i above = _mm_cmpgt_epi16(boxLow, _mm_max_epi16(_mm_max_epi16(a, b), d));
            const __m128i below = _mm_cmpgt_epi16(_mm_min_epi16(_mm_min_epi16(a, b), d), boxHigh);
            if ((_mm_movemask_epi8(_mm_or_si128(above, below)) & 0x3F) != 0) // x, y and z
                continue;
            const float distance = _mm_cvtss_f32(_mm_dp_ps(_mm_cvtepi32_ps(_mm_cvtepi16_epi32(eight(p))), plane, 0xF1));
            if (!(std::fabs(distance) > reach))
                break;
        }
        if (skipped == 0)
            return;
        if (s_mode == 2)
        {
            static R5900Context s_test;
            static uint64_t s_checked = 0, s_wrong = 0;
            s_test = *ctx;
            s_test.pc = 0u; // not this hook again
            for (int32_t i = 0; i < skipped; ++i)
            {
                uint16_t at[3];
                std::memcpy(at, rdram + triangle + 8u + static_cast<uint32_t>(i) * 8u, sizeof(at));
                for (int k = 0; k < 3; ++k)
                    s_test.vu0_vf[14 + k] = _mm_castsi128_ps(_mm_cvtepi16_epi32(eight(rdram + corners + at[k])));
                s_test.vu0_vf[17] = _mm_castsi128_ps(_mm_cvtepi16_epi32(eight(rdram + planes + static_cast<uint32_t>(i) * stride)));
                runtime.executeVU0Microprogram(const_cast<uint8_t *>(rdram), &s_test, 0x3A0u);
                if (s_test.vi[1] != 0u && s_wrong++ < 16u)
                    std::fprintf(stderr, "[lcs:collision] triangle %d of model 0x%x touches, skipped\n", index + 1 + i, model);
                if (++s_checked % 10'000'000u == 0u)
                    std::fprintf(stderr, "[lcs:collision] checked %llu, wrong %llu\n", (unsigned long long)s_checked,
                                 (unsigned long long)s_wrong);
            }
        }
        SET_GPR_S32(ctx, 16, index + skipped);
        SET_GPR_S32(ctx, 13, static_cast<int32_t>(triangle + static_cast<uint32_t>(skipped) * 8u));
        // The time those passes' backward branches would have counted.
        *runtime.eeScheduler().checkpointCycleRef() += static_cast<uint64_t>(skipped) * 8u;
    }

    void lcsMoviePushEndCode(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
    {
        // The LCS routine queues 00 00 01 B7 from .sdata at 0x003D7320.
        // Its caller retries until accepted. The HLE decoder consumes PSS
        // directly, so notify it instead of waiting on the unused EE ES ring.
        ps2_stubs::notifyMpegCdStreamEof(runtime);
        std::cerr << "[lcs:movie-end-code] notified host decoder" << std::endl;
        setReturnS32(ctx, 1);
        ctx->pc = getRegU32(ctx, 31);
    }

    void lcsMovieFinished(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t player = getRegU32(ctx, 4);
        const uint32_t returnPc = getRegU32(ctx, 31);
        g_lcsOrigMovieFinished(rdram, ctx, runtime);
        // Do not interpret an unfinished invocation's scratch registers.
        if (ctx->pc != returnPc)
            return;
        const bool guestDone = getRegU32(ctx, 2) != 0u;
        const bool hostEnded = ps2_stubs::isMpegStreamFinished(player, runtime);
        // The original also requires the unused legacy ES ring to drain. Use
        // the HLE query as a fallback; it requires producer EOF, an empty
        // decoded-frame queue, and completion of the presentation clock.
        R5900Context query = *ctx;
        SET_GPR_U32(&query, 4, player);
        ps2_stubs::sceMpegIsEnd(rdram, &query, runtime);
        const bool hostDone = getRegU32(&query, 2) != 0u;
        const int state = static_cast<int>(guestDone) * 4 + static_cast<int>(hostEnded) * 2 + static_cast<int>(hostDone);
        if (state != g_lcsLastMovieFinishedState)
        {
            std::cerr << "[lcs:movie-finished] player=0x" << std::hex << player << std::dec
                      << " guestDone=" << guestDone << " hostEnded=" << hostEnded
                      << " hostDone=" << hostDone << std::endl;
            g_lcsLastMovieFinishedState = state;
        }
        if (!guestDone && hostDone)
            setReturnS32(ctx, 1);
    }

    // ---------------------------------------------------------------------
    // Mouse look on foot: the follow-ped camera mode (CCam::Process_FollowPed,
    // 0x281E90, a0 = CCam; called from the camera update 0x27A380 for mode 4).
    //
    // That mode keeps the camera's real angles and their speeds:
    //   +0xF0 yaw (beta, [0, 2*pi); looking right decreases it), +0xF4 its speed
    //   +0xE0 pitch (alpha; front.z = sin(pitch)),             +0xE4 its speed
    // Every update it eases each speed towards "auto-turn + look stick" (the
    // auto-turn swings the camera behind the player's facing, read from the
    // ped matrix), adds the speed to the angle and builds the front vector
    // (+0x1C0) and position from the two angles. The camera update then
    // recomputes +0xD4/+0xD8 from that position, so those two are outputs.
    //
    // The mouse motion since the last update is added to the angles *before*
    // the mode runs, so the view turns that same frame, and the speeds are
    // cleared so no eased auto-turn pulls against it. While the player moves,
    // the ped's heading turns with the camera (as the VCS port does), so the
    // auto-turn target stays behind the view instead of springing it back.
    constexpr uint32_t kLcsCamsBase = 0x0043BE10u; // TheCamera.Cams[0]; 3 cameras, 0x2B0 apart
    constexpr uint32_t kLcsCamStride = 0x2B0u;
    constexpr uint32_t kLcsCamPitch = 0xE0u;
    constexpr uint32_t kLcsCamPitchSpeed = 0xE4u;
    constexpr uint32_t kLcsCamYaw = 0xF0u;
    constexpr uint32_t kLcsCamYawSpeed = 0xF4u;
    constexpr uint32_t kLcsCamTarget = 0x274u; // the followed entity
    // CPed heading (current, wanted), radians in [-pi, pi]; the ped matrix the
    // camera's auto-turn reads is rebuilt from it every frame. (Found as the
    // only ped fields equal to atan2(-forward.x, forward.y) across turns.)
    constexpr uint32_t kLcsPedHeading = 0x4E0u;
    constexpr uint32_t kLcsPedHeadingWanted = 0x4E4u;
    // Follow-ped settings (two variants, 0x3C apart, chosen by a global
    // flag). +0x18 caps the per-update automatic pitch correction, which eases
    // the pitch back to the mode's preferred height every update: with the
    // stick that is a spring-back, but it undoes any vertical mouse look.
    constexpr uint32_t kLcsFollowPedSettings = 0x003936D0u;
    constexpr uint32_t kLcsFollowPedSettingsStride = 0x3Cu;
    constexpr uint32_t kLcsAutoPitchRate = 0x18u;
    PS2Runtime::RecompiledFunction g_lcsOrigFollowPed = nullptr;

    float lcsReadF(const uint8_t *rdram, uint32_t address)
    {
        float v;
        std::memcpy(&v, rdram + address, 4);
        return v;
    }

    void lcsWriteF(uint8_t *rdram, uint32_t address, float v) { std::memcpy(rdram + address, &v, 4); }

    void lcsFreeAimUndoOffset(uint8_t *rdram);
    void lcsFreeAimPedCam(uint8_t *rdram, PS2Runtime *runtime, uint32_t cam);

    void lcsAimCarryCam(uint8_t *rdram, PS2Runtime *runtime, uint32_t cam, uint32_t ped);
    bool lcsAiming(const uint8_t *rdram, PS2Runtime *runtime);

    void lcsForgetVehicleView();
    bool g_lcsFollowSlides = false; // this update's camera slides along walls because we said so

    void lcsFollowPed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        lcsForgetVehicleView();
        // Last update's free-aim shoulder offset comes off first: the camera
        // logic must build on its own values.
        lcsFreeAimUndoOffset(rdram);
        const uint32_t cam = getRegU32(ctx, 4);
        const bool camOk = cam >= kLcsCamsBase && cam <= kLcsCamsBase + 2u * kLcsCamStride &&
                           ((cam - kLcsCamsBase) % kLcsCamStride) == 0u;
        float yaw = 0.0f, pitch = 0.0f;
        const bool captured = runtime->padBackend().consumeMouseLook(yaw, pitch);
        const bool apply = camOk && captured && (yaw != 0.0f || pitch != 0.0f) && std::isfinite(yaw + pitch);
        const uint32_t ped = camOk ? vcsRead32(rdram, cam + kLcsCamTarget) : 0u;
        const bool pedOk = ped >= 0x00100000u && ped + 0x1400u <= PS2_RAM_SIZE && (ped & 3u) == 0u;
        if (apply)
        {
            constexpr float kTwoPi = 6.2831853f;
            float yawAngle = std::fmod(lcsReadF(rdram, cam + kLcsCamYaw) - yaw, kTwoPi);
            if (yawAngle < 0.0f)
                yawAngle += kTwoPi;
            lcsWriteF(rdram, cam + kLcsCamYaw, yawAngle);
            // (The right stick turns the camera through these speeds.)
            const bool together = runtime->padBackend().lookStickWithMotion();
            // The mode eases that speed towards what the view lacks, by 1/6 per
            // update at 60 a second: a turn added here counts as too much and
            // was all taken back within some updates. Take that share out first.
            const float share = ps2HostSettings().fps60 ? 0.2f : 0.275f; // measured at both rates
            lcsWriteF(rdram, cam + kLcsCamYawSpeed, together ? lcsReadF(rdram, cam + kLcsCamYawSpeed) - yaw * share : 0.0f);
            // The mode clamps the pitch to its own limits; the view can also stop
            // short of them (looking up lowers the camera until it meets the
            // ground). Do not wind the angle up past what the view showed last
            // update (front.z = sin(pitch) when nothing is in the way), or
            // moving back the other way would do nothing until it unwound.
            const float kPitchSlack = lcsAiming(rdram, runtime) ? 0.15f : 0.05f; // aiming by a wall, it shows less than it is
            const float shown = std::asin(std::clamp(lcsReadF(rdram, cam + 0x1C8u), -1.0f, 1.0f));
            float pitchAngle = lcsReadF(rdram, cam + kLcsCamPitch) + pitch;
            if (pitch > 0.0f)
                pitchAngle = std::min(pitchAngle, std::max(shown + kPitchSlack, lcsReadF(rdram, cam + kLcsCamPitch)));
            else if (pitch < 0.0f)
                pitchAngle = std::max(pitchAngle, std::min(shown - kPitchSlack, lcsReadF(rdram, cam + kLcsCamPitch)));
            lcsWriteF(rdram, cam + kLcsCamPitch, pitchAngle);
            if (!together)
                lcsWriteF(rdram, cam + kLcsCamPitchSpeed, 0.0f);
        }
        // Looked around with the right stick, the camera slides along the ground
        // and the walls. Without it (mouse, gyro) it stopped where it first
        // touched: looking up ended at 20 degrees instead of 45, and the camera
        // stayed behind there. Its own count for that, 0x3D6EA8 (2 after a
        // touch), does the same as the stick; and it keeps the view from
        // swinging round corners by itself, which is the aim here. That way also
        // stops at people and cars passing behind the player (see
        // lcsLineOfSightHook): only at buildings when it was not the stick.
        g_lcsFollowSlides = camOk && (lcsAiming(rdram, runtime) || (captured && lcsReadF(rdram, cam + kLcsCamPitch) > 0.2f));
        if (g_lcsFollowSlides)
            vcsWrite32(rdram, 0x003D6EA8u, 2u);
        const float yawBefore = camOk ? lcsReadF(rdram, cam + kLcsCamYaw) : 0.0f;
        const float pitchBefore = camOk ? lcsReadF(rdram, cam + kLcsCamPitch) : 0.0f;

        // While the mouse has the camera, the pitch stays where it is put: the
        // automatic correction is off until the mouse is released. (Set for
        // as long as that lasts, not around this call: the runtime can resume
        // the mode part-way through after this hook has returned.)
        static float s_autoPitchRate[2] = {};
        static bool s_pitchHeld = false;
        // The right stick tilts the camera through the same correction: with it
        // off, up and down did nothing in fullscreen, where the mouse always is.
        const bool holdPitch = captured && !runtime->padBackend().lookStickUpDown();
        if (camOk && holdPitch != s_pitchHeld)
        {
            for (uint32_t i = 0; i < 2u; ++i)
            {
                const uint32_t address = kLcsFollowPedSettings + i * kLcsFollowPedSettingsStride + kLcsAutoPitchRate;
                if (holdPitch)
                {
                    s_autoPitchRate[i] = lcsReadF(rdram, address);
                    lcsWriteF(rdram, address, 0.0f);
                }
                else
                {
                    lcsWriteF(rdram, address, s_autoPitchRate[i]);
                }
            }
            s_pitchHeld = holdPitch;
        }
        if (camOk && pedOk)
            lcsAimCarryCam(rdram, runtime, cam, ped);
        // The camera follows the player's heading: not our turn of the body.
        float turned = 0.0f, straight = 0.0f;
        AimStraightFront front;
        const bool hide = camOk && pedOk && std::abs(g_aimWalk.turn) > 0.001f && lcsAiming(rdram, runtime);
        if (hide)
        {
            turned = lcsReadF(rdram, ped + kLcsPedHeading);
            straight = std::remainder(turned - g_aimWalk.turn, 6.2831853f);
            ctx->f[12] -= g_aimWalk.turn; // the same, as the direction to settle behind
            lcsWriteF(rdram, ped + kLcsPedHeading, straight);
            front.hide(rdram, ped, straight);
        }
        g_lcsOrigFollowPed(rdram, ctx, runtime);
        if (hide)
            front.show(rdram, ped);
        if (hide && lcsReadF(rdram, ped + kLcsPedHeading) == straight)
            lcsWriteF(rdram, ped + kLcsPedHeading, turned);
        if (camOk)
            lcsFreeAimPedCam(rdram, runtime, cam);

        if (!camOk || !pedOk)
            return;
        // Walking: on-foot movement is camera-relative, so turn the player with
        // the view. Turning only the camera leaves the auto-turn aiming behind
        // the old facing, and a fast turn swings the wanted heading far enough
        // for the game to answer with a skid stop.
        const float vx = lcsReadF(rdram, ped + 0x70u), vy = lcsReadF(rdram, ped + 0x74u);
        if (apply && yaw != 0.0f && vx * vx + vy * vy > 0.0001f && ps2HostSettings().footCamera != kFootFree)
            for (uint32_t off : {kLcsPedHeading, kLcsPedHeadingWanted})
            {
                const float heading = lcsReadF(rdram, ped + off);
                if (std::isfinite(heading))
                    lcsWriteF(rdram, ped + off, std::remainder(heading - yaw, 6.2831853f));
            }
        static const bool s_debug = std::getenv("PS2X_MOUSELOOK_DEBUG") != nullptr;
        if (s_debug)
        {
            static uint64_t s_n = 0;
            if ((s_n++ % 15u) == 0u || apply)
            {
                std::fprintf(stderr,
                             "[mouselook] f=%llu in=%.4f,%.4f yaw %.4f->%.4f spd %.4f pitch %.4f->%.4f spd %.4f frontZ %.3f "
                             "pedHeading %.4f vel %.3f\n",
                             (unsigned long long)g_ps2PresentedFrameCounter.load(std::memory_order_relaxed), yaw, pitch,
                             yawBefore, lcsReadF(rdram, cam + kLcsCamYaw), lcsReadF(rdram, cam + kLcsCamYawSpeed),
                             pitchBefore, lcsReadF(rdram, cam + kLcsCamPitch), lcsReadF(rdram, cam + kLcsCamPitchSpeed),
                             lcsReadF(rdram, cam + 0x1C8u),
                             std::atan2(-lcsReadF(rdram, ped + 0x10u), lcsReadF(rdram, ped + 0x14u)),
                             std::sqrt(vx * vx + vy * vy));
            }
        }
    }

    // ---------------------------------------------------------------------
    // Mouse look in vehicles (the PS2 game has none), as in the VCS port: a
    // look offset applied to the vehicle camera's *result* - the active CCam's
    // Front (+0x1C0), Source (+0x1D0) and its copy (+0x1E0), Up (+0x1F0) - on
    // entry to 0x287020, which CCamera::Process calls on the active camera right
    // after the camera update (0x27A380), before it builds TheCamera and the
    // RenderWare camera from it. Everything derived from the camera (culling,
    // sky, water) then follows; rotating TheCamera or the RenderWare frame
    // instead left the sky and world drawn for the unrotated view in VCS (grey
    // sky, missing world). The game's own vectors are put back before the next
    // vehicle-camera update (0x283EB8, modes 18/22) so its logic never builds on
    // the offset. The offset eases back after ~1.5 s without mouse motion.
    constexpr uint32_t kLcsCamVectors = 0x1C0u; // Front, Source, Source copy, Up
    constexpr uint32_t kLcsCamVectorsSize = 0x40u;
    constexpr uint32_t kLcsLineOfSight = 0x00174538u;  // CWorld::ProcessLineOfSight
    constexpr uint32_t kLcsIgnoreEntity = 0x003D9CA4u; // CWorld::pIgnoreEntity
    PS2Runtime::RecompiledFunction g_lcsOrigFollowCar = nullptr;
    PS2Runtime::RecompiledFunction g_lcsOrigAfterCamProcess = nullptr;

    struct LcsCarLook
    {
        float yaw = 0.0f, pitch = 0.0f; // radians; yaw positive = look right, pitch positive = look up
        uint32_t idleUpdates = 0;
        uint32_t cam = 0;   // CCam of the last vehicle-camera update
        uint64_t frame = 0; // presented frame of that update
        bool pending = false; // as in VCS: only that update's own view is turned
        uint32_t vehicle = 0; // the one driven then; 0 once on foot
        VehicleSideView side;
        VehicleView view;
    };
    LcsCarLook g_lcsCarLook;
    void lcsForgetVehicleView() { g_lcsCarLook.vehicle = 0u; }

    // The vectors the rotation replaced and what it left there: put back only
    // if the game has not rewritten them itself in the meantime.
    struct LcsCamBackup
    {
        uint32_t cam = 0;
        uint8_t original[kLcsCamVectorsSize] = {};
        uint8_t written[kLcsCamVectorsSize] = {};
    };
    LcsCamBackup g_lcsCamBackup;

    // Wall stop, measured after the game's camera processing and applied by
    // the next frame's rotation (the raycast is a guest call that can yield and
    // unwind the hook, so it must not run before the game's own processing).
    struct LcsCarWall
    {
        uint32_t cam = 0;
        bool clamp = false, raised = false;
        float position[3] = {}, front[3] = {}, up[3] = {};
        uint32_t desiredCam = 0;
        float desired[3] = {}; // where the rotation put the camera, unclamped
        float desiredFront[3] = {};
    };
    LcsCarWall g_lcsCarWall;

    // pIgnoreEntity is set around the raycast; a yield inside it skips the
    // restore, so it is re-asserted at the start of the next camera hook.
    uint32_t g_lcsIgnoreSaved = 0u;
    bool g_lcsIgnoreDirty = false;

    void lcsRecoverIgnore(uint8_t *rdram)
    {
        if (g_lcsIgnoreDirty)
        {
            std::memcpy(rdram + kLcsIgnoreEntity, &g_lcsIgnoreSaved, 4);
            g_lcsIgnoreDirty = false;
        }
    }

    void lcsRestoreCamBackup(uint8_t *rdram)
    {
        LcsCamBackup &backup = g_lcsCamBackup;
        if (backup.cam == 0u)
            return;
        if (std::memcmp(rdram + backup.cam + kLcsCamVectors, backup.written, kLcsCamVectorsSize) == 0)
            std::memcpy(rdram + backup.cam + kLcsCamVectors, backup.original, kLcsCamVectorsSize);
        backup.cam = 0u;
    }

    void lcsRotateAxis(float v[3], const float axis[3], float angle)
    {
        // Rodrigues rotation about a unit axis.
        const float c = std::cos(angle), sn = std::sin(angle);
        const float dot = axis[0] * v[0] + axis[1] * v[1] + axis[2] * v[2];
        const float cross[3] = {axis[1] * v[2] - axis[2] * v[1], axis[2] * v[0] - axis[0] * v[2],
                                axis[0] * v[1] - axis[1] * v[0]};
        for (int i = 0; i < 3; ++i)
            v[i] = v[i] * c + cross[i] * sn + axis[i] * dot * (1.0f - c);
    }

    // CWorld::ProcessLineOfSight(p1, p2, colPoint&, entity*&, buildings,
    // vehicles, peds, objects, dummies, ignoreSeeThrough, ignoreSomeObjects, ...)
    // with the arguments the vehicle camera passes (0x2859A4); ignores the
    // entity at pIgnoreEntity. Runs on the game thread from a hook, with a
    // scratch stack frame; true and the hit point when blocked.
    PS2Runtime::RecompiledFunction g_lcsOrigLineOfSight = nullptr; // the game's, under lcsLineOfSightHook

    bool lcsLineOfSightBlocked(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const float from[3],
                               const float to[3], uint32_t ignoreEntity, float hit[3], bool peds = false)
    {
        const PS2Runtime::RecompiledFunction s_lineOfSight =
            g_lcsOrigLineOfSight ? g_lcsOrigLineOfSight : runtime->lookupFunction(kLcsLineOfSight);
        if (!s_lineOfSight)
            return false;
        const R5900Context saved = *ctx;
        const uint32_t sp = (getRegU32(ctx, 29) - 0x100u) & ~0xFu;
        uint32_t oldIgnore = 0;
        std::memcpy(&oldIgnore, rdram + kLcsIgnoreEntity, 4);
        std::memcpy(rdram + kLcsIgnoreEntity, &ignoreEntity, 4);
        g_lcsIgnoreSaved = oldIgnore;
        g_lcsIgnoreDirty = true;
        std::memset(rdram + sp, 0, 0xC0u);
        std::memcpy(rdram + sp + 0x40u, from, 12);
        std::memcpy(rdram + sp + 0x50u, to, 12);
        const uint32_t one = 1u;
        std::memcpy(rdram + sp + 0x08u, &one, 4); // ignoreSeeThrough
        std::memcpy(rdram + sp + 0x10u, &one, 4); // ignoreSomeObjects
        SET_GPR_U32(ctx, 29, sp);
        SET_GPR_U32(ctx, 4, sp + 0x40u);
        SET_GPR_U32(ctx, 5, sp + 0x50u);
        SET_GPR_U32(ctx, 6, sp + 0x60u); // CColPoint
        SET_GPR_U32(ctx, 7, sp + 0xA0u); // CEntity *
        SET_GPR_U32(ctx, 8, 1u);         // buildings
        SET_GPR_U32(ctx, 9, 1u);         // vehicles
        SET_GPR_U32(ctx, 10, peds ? 1u : 0u); // peds
        SET_GPR_U32(ctx, 11, 1u);        // objects
        // Whole: cut short by a scheduler checkpoint it gave no hit, or one at
        // 0,0,0, for a frame (the raised gun and the walls behind the camera).
        runtime->eeScheduler().beginHostCall();
        s_lineOfSight(rdram, ctx, runtime);
        runtime->eeScheduler().endHostCall();
        const bool blocked = (getRegU32(ctx, 2) & 0xFFu) != 0u;
        if (blocked)
            std::memcpy(hit, rdram + sp + 0x60u, 12);
        std::memcpy(rdram + kLcsIgnoreEntity, &oldIgnore, 4);
        g_lcsIgnoreDirty = false;
        *ctx = saved;
        return blocked && std::isfinite(hit[0] + hit[1] + hit[2]);
    }

    bool lcsCarLookWalls()
    {
        static const bool s_on = []()
        {
            const char *env = std::getenv("PS2X_CARLOOK_WALLS");
            return env == nullptr || std::atoi(env) != 0;
        }();
        return s_on;
    }

    FILE *lcsCarLookLog()
    {
        static FILE *s_log = []() -> FILE *
        {
            const char *path = std::getenv("PS2X_CARLOOK_DEBUG");
            return path ? std::fopen(path, "a") : nullptr;
        }();
        return s_log;
    }

    void lcsRotateVehicleCam(uint8_t *rdram, uint32_t cam)
    {
        LcsCarLook &look = g_lcsCarLook;
        if (look.yaw == 0.0f && look.pitch == 0.0f)
            return;
        if (cam + kLcsCamTarget + 4u > PS2_RAM_SIZE)
            return;
        const uint32_t target = vcsRead32(rdram, cam + kLcsCamTarget);
        if (target < 0x00100000u || target + 0x40u > PS2_RAM_SIZE)
            return;
        float *c = reinterpret_cast<float *>(rdram + cam + kLcsCamVectors);
        float *front = c, *source = c + 4, *sourceCopy = c + 8, *up = c + 12;
        float pivot[3];
        std::memcpy(pivot, rdram + target + 0x30u, 12);
        const float offset0[3] = {source[0] - pivot[0], source[1] - pivot[1], source[2] - pivot[2]};
        float pitchAxis[3] = {front[1], -front[0], 0.0f}; // horizontal, to the right of Front
        const float axisLength = std::sqrt(pitchAxis[0] * pitchAxis[0] + pitchAxis[1] * pitchAxis[1]);
        if (!std::isfinite(axisLength) || axisLength < 1.0e-4f || !std::isfinite(offset0[0] + offset0[1] + offset0[2]))
            return;
        pitchAxis[0] /= axisLength;
        pitchAxis[1] /= axisLength;
        const float zAxis[3] = {0.0f, 0.0f, 1.0f};
        // Pitch about the horizontal right axis, then yaw about Z (Z up:
        // looking right is clockwise seen from above).
        auto rotate = [&](float v[3], float pitch)
        {
            lcsRotateAxis(v, pitchAxis, pitch);
            lcsRotateAxis(v, zAxis, -look.yaw);
        };

        // Looking up swings the camera down around the vehicle: stop it just
        // above the vehicle's origin, which sits on the road (below it the
        // camera would look at the road from underneath).
        constexpr float kGroundAbovePivot = 0.25f;
        auto cameraZ = [&](float pitch)
        {
            float o[3] = {offset0[0], offset0[1], offset0[2]};
            rotate(o, pitch);
            return pivot[2] + o[2];
        };
        const float floorZ = pivot[2] + kGroundAbovePivot;
        if (look.pitch > 0.0f && cameraZ(look.pitch) < floorZ)
        {
            float lo = 0.0f, hi = look.pitch;
            if (cameraZ(0.0f) < floorZ)
                hi = 0.0f;
            for (int iteration = 0; iteration < 16 && hi > 0.0f; ++iteration)
            {
                const float mid = 0.5f * (lo + hi);
                (cameraZ(mid) < floorZ ? hi : lo) = mid;
            }
            look.pitch = lo; // further "up" movement stops here instead of piling up
        }

        LcsCamBackup &backup = g_lcsCamBackup;
        backup.cam = cam;
        std::memcpy(backup.original, c, kLcsCamVectorsSize);
        for (float *v : {front, up})
        {
            float r[3] = {v[0], v[1], v[2]};
            rotate(r, look.pitch);
            std::memcpy(v, r, sizeof(r));
        }
        for (float *v : {source, sourceCopy}) // positions: about the pivot
        {
            float o[3] = {v[0] - pivot[0], v[1] - pivot[1], v[2] - pivot[2]};
            rotate(o, look.pitch);
            for (int i = 0; i < 3; ++i)
                v[i] = pivot[i] + o[i];
        }
        LcsCarWall &wall = g_lcsCarWall;
        std::memcpy(wall.desired, source, sizeof(wall.desired));
        std::memcpy(wall.desiredFront, front, sizeof(wall.desiredFront));
        wall.desiredCam = cam;
        const bool clamp = lcsCarLookWalls() && wall.clamp && wall.cam == cam;
        if (clamp)
        {
            for (float *v : {source, sourceCopy})
                std::memcpy(v, wall.position, sizeof(wall.position));
            if (wall.raised)
            {
                std::memcpy(front, wall.front, sizeof(wall.front));
                std::memcpy(up, wall.up, sizeof(wall.up));
            }
        }
        std::memcpy(backup.written, c, kLcsCamVectorsSize);
        if (FILE *log = lcsCarLookLog())
            std::fprintf(log, "f=%llu rotate cam=0x%x yaw=%.3f pitch=%.3f clamp=%d raised=%d src=(%.2f,%.2f,%.2f)\n",
                         (unsigned long long)g_ps2PresentedFrameCounter.load(std::memory_order_relaxed), cam, look.yaw,
                         look.pitch, clamp ? 1 : 0, (clamp && wall.raised) ? 1 : 0, source[0], source[1], source[2]);
    }

    void lcsMeasureCarWall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam)
    {
        LcsCarLook &look = g_lcsCarLook;
        LcsCarWall &wall = g_lcsCarWall;
        // The previous clamp stands until this measurement completes (the
        // raycast can yield; clearing first made the clamp alternate).
        wall.cam = cam;
        if (!lcsCarLookWalls() || (look.yaw == 0.0f && look.pitch == 0.0f))
        {
            wall.clamp = wall.raised = false;
            return;
        }
        const uint32_t target = vcsRead32(rdram, cam + kLcsCamTarget);
        if (target < 0x00100000u || target + 0x40u > PS2_RAM_SIZE)
            return;
        float pivot[3];
        std::memcpy(pivot, rdram + target + 0x30u, 12);
        const float *rendered = reinterpret_cast<const float *>(rdram + cam + kLcsCamVectors + 0x10u);
        // Aim at the unclamped pose: the clamped one is in free space in front
        // of the wall, and measuring to it would release the clamp every other
        // frame.
        const float *camera = wall.desiredCam == cam ? wall.desired : rendered;
        float hit[3];
        if (!lcsLineOfSightBlocked(rdram, ctx, runtime, pivot, camera, target, hit))
        {
            wall.clamp = wall.raised = false;
            return;
        }
        // A hit behind the vehicle, or well past the camera, is not a wall to
        // pull the camera in front of.
        const float toCam[3] = {camera[0] - pivot[0], camera[1] - pivot[1], camera[2] - pivot[2]};
        const float toHit[3] = {hit[0] - pivot[0], hit[1] - pivot[1], hit[2] - pivot[2]};
        const float camLen2 = toCam[0] * toCam[0] + toCam[1] * toCam[1] + toCam[2] * toCam[2];
        const float along = toCam[0] * toHit[0] + toCam[1] * toHit[1] + toCam[2] * toHit[2];
        if (camLen2 <= 1.0e-6f || along < 0.0f || along > camLen2 * 1.25f)
        {
            wall.clamp = wall.raised = false;
            return;
        }
        float toPivot[3] = {pivot[0] - hit[0], pivot[1] - hit[1], pivot[2] - hit[2]};
        const float length = std::sqrt(toPivot[0] * toPivot[0] + toPivot[1] * toPivot[1] + toPivot[2] * toPivot[2]);
        constexpr float kWallGap = 0.8f;
        const float pull = length > kWallGap ? kWallGap / length : 0.0f;
        float position[3];
        for (int i = 0; i < 3; ++i)
            position[i] = hit[i] + toPivot[i] * pull;
        // Publish now: the ceiling raycast below can yield.
        std::memcpy(wall.position, position, sizeof(position));
        wall.raised = false;
        wall.clamp = true;
        // No room beside the vehicle: rise above it and look down at it,
        // unless that is blocked too (a low ceiling).
        constexpr float kMinDistance = 3.0f; // nearer than this the camera would be in a car's body
        const float dx = position[0] - pivot[0], dy = position[1] - pivot[1], dz = position[2] - pivot[2];
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (distance >= kMinDistance)
            return;
        float raised[3] = {position[0], position[1], position[2] + (kMinDistance - distance) * 1.2f};
        float ceiling[3];
        if (lcsLineOfSightBlocked(rdram, ctx, runtime, pivot, raised, target, ceiling))
            return;
        const float lookAt[3] = {pivot[0], pivot[1], pivot[2] + 0.3f};
        float f[3] = {lookAt[0] - raised[0], lookAt[1] - raised[1], lookAt[2] - raised[2]};
        const float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
        if (fl <= 1.0e-3f)
            return;
        for (float &x : f)
            x /= fl;
        blendTowards(f, wall.desiredFront, kMinDistance - distance);
        float u[3] = {-f[2] * f[0], -f[2] * f[1], 1.0f - f[2] * f[2]}; // world Z made perpendicular to Front
        const float ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
        if (ul <= 1.0e-3f)
            return;
        std::memcpy(wall.front, f, sizeof(f));
        for (int i = 0; i < 3; ++i)
            wall.up[i] = u[i] / ul;
        std::memcpy(wall.position, raised, sizeof(raised));
        wall.raised = true;
    }

    uint32_t lcsPlayerPed(const uint8_t *rdram);

    uint32_t lcsPlayerVehicle(const uint8_t *rdram);

    // As in VCS: model info +0x150 (kind in bits 16-19 of +0xD0, as 0x3279D0
    // reads them: 2 helicopter, 4 plane), model number +0x58.
    bool lcsVehicleHasSideViews(const uint8_t *rdram, uint32_t vehicle)
    {
        const uint32_t info = vehicle != 0u && vehicle <= PS2_RAM_SIZE - 0x160u ? vcsRead32(rdram, vehicle + 0x150u) : 0u;
        if (info < 0x00100000u || info > PS2_RAM_SIZE - 0xD4u)
            return false;
        const uint32_t kind = (vcsRead32(rdram, info + 0xD0u) >> 16) & 0xFu;
        return kind != 2u && kind != 4u;
    }

    bool lcsVehicleHasOwnGun(const uint8_t *rdram, uint32_t vehicle)
    {
        const int model = static_cast<int16_t>(vcsRead32(rdram, vehicle + 0x58u));
        return model == 138 || model == 162; // fire truck, Rhino
    }

    // The vehicle camera mode: entry only (the runtime can resume a hooked
    // function part-way through, so nothing here depends on running after it).
    void lcsFollowCar(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        lcsRecoverIgnore(rdram);
        lcsRestoreCamBackup(rdram);
        LcsCarLook &look = g_lcsCarLook;
        const uint64_t now = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        const uint32_t vehicle = lcsPlayerVehicle(rdram);
        const int mode = vehicleCameraMode();
        if (now > look.frame + 4u)
        {
            // As in VCS: a new stretch starts straight, a paused one may go on.
            if (mode == kCameraCentres || mode == kCameraFixed || vehicle == 0u || vehicle != look.vehicle)
            {
                look.yaw = look.pitch = 0.0f;
                look.view.restart();
            }
            look.view.known = false;
        }
        look.vehicle = vehicle;
        look.cam = getRegU32(ctx, 4);
        look.frame = now;
        look.pending = true;
        float yaw = 0.0f, pitch = 0.0f;
        const bool captured = runtime->padBackend().consumeMouseLook(yaw, pitch);
        const bool sideViews = lcsVehicleHasSideViews(rdram, vehicle);
        if (look.side.update(runtime->padBackend(), sideViews, look.yaw, look.pitch, look.idleUpdates))
            ; // the game's own side view
        else if (mode == kCameraFixed)
            look.yaw = look.pitch = 0.0f;
        else if (captured && (yaw != 0.0f || pitch != 0.0f) && std::isfinite(yaw + pitch))
        {
            look.yaw = std::remainder(look.yaw + yaw, 6.2831853f);
            look.pitch = std::clamp(look.pitch + pitch, -0.6f, 0.9f);
            look.idleUpdates = 0;
            look.view.mouseMoved();
        }
        else if (++look.idleUpdates > 45u && mode == kCameraCentres) // ~1.5 s at 30 camera updates a second
        {
            look.yaw *= 0.9f;
            look.pitch *= 0.9f;
        }
        if (mode == kCameraCentres && std::fabs(look.yaw) < 1.0e-3f && std::fabs(look.pitch) < 1.0e-3f)
            look.yaw = look.pitch = 0.0f;
        runtime->padBackend().setVehicleLook(look.yaw, sideViews && !lcsVehicleHasOwnGun(rdram, vehicle));
        static FILE *s_log = []() -> FILE *
        {
            const char *path = std::getenv("PS2X_CARLOOK_DEBUG");
            return path ? std::fopen(path, "a") : nullptr;
        }();
        if (s_log)
            std::fprintf(s_log, "f=%llu followCar yaw=%.3f pitch=%.3f side=%d fire=%d heading=%.3f\n", (unsigned long long)now, look.yaw,
                         look.pitch, look.side.active ? 1 : 0, runtime->padBackend().sideFire(), look.view.heading);
        g_lcsOrigFollowCar(rdram, ctx, runtime);
    }

    // 0x287020(active CCam): the vehicle camera's result is final and TheCamera
    // is not built from it yet.
    // ------------------------------------------------------------- free aim
    // Ported from VCS (modern controls; the pad withholds the lock-on button
    // while the aim is held, see PSPadBackend::setFreeAimProbe). While aiming:
    //  - standing, the player turns to face where the camera looks;
    //  - the camera slides over the right shoulder (undone before the next
    //    camera update, like the vehicle look offset);
    //  - the crosshair ray (camera through screen centre) is cast once per
    //    camera update after the game's own processing;
    //  - the player's instant-hit shots are turned from the ped's facing to
    //    that point at CWorld::ProcessLineOfSight (0x174538) when it is called
    //    by the shot wrapper 0x2B0BD0 (matched to VCS 0x2D0870; returns to
    //    0x2B0C18, its caller's return address at sp+0x30) from
    //    CWeapon::FireInstantHit (0x2A4BF8-0x2A5D30, shooter in s3).
    // LCS ped: current weapon slot (s8) +0x6B8, weapons +0x594 (0x1C each,
    // type +0); heading +0x4E0 / +0x4E4; matrix forward +0x10.
    struct LcsFreeAim
    {
        bool held = false;        // aiming this camera update
        float blend = 0.0f;       // shoulder offset, eased in and out (0..1)
        float room = 1.0f;        // the part of it that fits beside the walls (aimOffsetRoom)
        uint32_t pedCam = 0;      // the on-foot CCam of the last update
        bool pending = false; // the view of that update is still to be moved
        bool aimValid = false;
        float aimPoint[3] = {};   // where the crosshair ray meets the world (or its far end)
        float posePoint[3] = {};  // the same for the raised gun (see aimPosePoint)
        uint64_t aimFrame = 0;
        uint32_t offsetCam = 0;   // the shoulder offset's undo (Front, Source, copy, Up)
        float original[4][3] = {};
        float written[4][3] = {};
    };
    LcsFreeAim g_lcsFreeAim;

    uint32_t lcsPlayerPed(const uint8_t *rdram)
    {
        const uint32_t index = rdram[0x003D9BC8u];
        if (index >= 2u)
            return 0u;
        const uint32_t ped = vcsRead32(rdram, 0x00408E40u + index * 0x190u);
        return ped >= 0x00100000u && ped + 0x1000u <= PS2_RAM_SIZE && (ped & 3u) == 0u ? ped : 0u;
    }

    bool lcsFreeAimWeapon(const uint8_t *rdram)
    {
        // Guns only: handgun (3), shotgun (4), SMG (5), rifle (6) and heavy (7)
        // slots; not melee / thrown, and not the sniper slot (8) or the rocket
        // launcher (type 30), which keep their own sights. The weapon type is
        // the first word of each 0x1C-byte weapon (weapon cheat: 17, 19, 22, 27,
        // 31 in slots 3..7, 28 = sniper in slot 8).
        const uint32_t ped = lcsPlayerPed(rdram);
        if (ped == 0u || ps2_game_overrides::detail::lcsPlayerInVehicle(rdram))
            return false;
        const int slot = static_cast<int8_t>(rdram[ped + 0x6B8u]);
        if (slot < 3 || slot > 7)
            return false;
        const uint32_t type = vcsRead32(rdram, ped + 0x594u + static_cast<uint32_t>(slot) * 0x1Cu);
        return type != 0u && type != 30u;
    }

    void lcsFreeAimUndoOffset(uint8_t *rdram)
    {
        LcsFreeAim &aim = g_lcsFreeAim;
        if (aim.offsetCam == 0u)
            return;
        for (uint32_t f = 0; f < 4u; ++f)
        {
            const uint32_t at = aim.offsetCam + kLcsCamVectors + f * 0x10u;
            if (std::memcmp(rdram + at, aim.written[f], 12) == 0)
                std::memcpy(rdram + at, aim.original[f], 12);
        }
        aim.offsetCam = 0u;
    }

    bool lcsAimPose(const uint8_t *rdram, PS2Runtime *runtime);
    float lcsAimHeading(const uint8_t *rdram);

    void lcsFreeAimPedCam(uint8_t *rdram, PS2Runtime *runtime, uint32_t cam)
    {
        LcsFreeAim &aim = g_lcsFreeAim;
        aim.held = ps2HostSettings().freeAim && runtime->padBackend().freeAimHeld() && lcsFreeAimWeapon(rdram);
        if (aim.blend == 0.0f)
            aim.room = 1.0f; // not the last aim's
        aim.blend = std::clamp(aim.blend + (aim.held ? 0.25f : -0.25f), 0.0f, 1.0f);
        aim.pedCam = cam;
        aim.pending = true;
        g_ps2Crosshair.store(aim.held, std::memory_order_relaxed);
        static const bool s_log = std::getenv("PS2X_FREE_AIM_LOG") != nullptr;
        if (s_log)
        {
            static bool s_lastHeld = false;
            if (aim.held != s_lastHeld)
                std::fprintf(stderr, "[freeaim] f=%llu held=%d (pad %d, weapon %d)\n",
                             (unsigned long long)g_ps2PresentedFrameCounter.load(std::memory_order_relaxed), aim.held ? 1 : 0,
                             runtime->padBackend().freeAimHeld() ? 1 : 0, lcsFreeAimWeapon(rdram) ? 1 : 0);
            s_lastHeld = aim.held;
        }
        if (static uint64_t s_next = 0; s_log && aim.held && g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) >= s_next)
        {
            s_next = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) + 10u;
            const uint32_t p = lcsPlayerPed(rdram);
            std::fprintf(stderr, "[freeaim] v=%llu pose %d moving %d state %u move %u target 0x%x own %u heading %.2f -> %.2f camera %.2f at %.2f %.2f\n",
                         (unsigned long long)runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed),
                         lcsAimPose(rdram, runtime) ? 1 : 0, runtime->padBackend().movingInput() ? 1 : 0,
                         vcsRead32(rdram, p + 0x34Cu), vcsRead32(rdram, p + 0x354u), vcsRead32(rdram, p + 0x6BCu),
                         vcsRead32(rdram, p + 0xCBCu) * 100u + static_cast<int8_t>(rdram[p + 0x6B8u]), lcsReadF(rdram, p + kLcsPedHeading), lcsReadF(rdram, p + kLcsPedHeadingWanted),
                         std::atan2(-lcsReadF(rdram, cam + kLcsCamVectors), lcsReadF(rdram, cam + kLcsCamVectors + 4u)),
                         lcsReadF(rdram, p + 0x30u), lcsReadF(rdram, p + 0x34u));
        }
        if (!aim.held)
            g_aimWalk = {};
        // Face the camera (walking: see lcsMouseCamera).
        if (!aim.held || runtime->padBackend().movingInput())
            return;
        const uint32_t ped = lcsPlayerPed(rdram);
        if (ped == 0u)
            return;
        g_aimWalk.stand();
        const float heading = std::remainder(lcsAimHeading(rdram) + g_aimWalk.turn, 6.2831853f); // headings point along (-sin h, cos h)
        if (std::isfinite(heading))
            for (uint32_t off : {kLcsPedHeading, kLcsPedHeadingWanted})
                lcsWriteF(rdram, ped + off, heading);
    }

    // Over the right shoulder: Source (and its copy) moved right, a little
    // down and in, the view levelled up a little.
    void lcsFreeAimOffsetCam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam)
    {
        LcsFreeAim &aim = g_lcsFreeAim;
        lcsFreeAimUndoOffset(rdram); // never stack two
        float *c = reinterpret_cast<float *>(rdram + cam + kLcsCamVectors);
        float *front = c, *source = c + 4, *copy = c + 8, *up = c + 12;
        float right[3] = {front[1] * up[2] - front[2] * up[1], front[2] * up[0] - front[0] * up[2],
                          front[0] * up[1] - front[1] * up[0]};
        const float length = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
        if (!(length > 1e-4f) || !std::isfinite(length))
            return;
        for (float &v : right)
            v /= length;
        float *fields[4] = {front, source, copy, up};
        for (int f = 0; f < 4; ++f)
            std::memcpy(aim.original[f], fields[f], 12);
        const float b = aim.blend;
        constexpr float kTiltUp = 0.12f; // ~7 degrees
        // Off a wall, the game moves the camera and then looks back at the
        // player from there: the aim turned with every touch. Look along the
        // camera's own angles instead (as it does at 0x283220).
        {
            const float yaw = lcsReadF(rdram, cam + kLcsCamYaw), pitch = lcsReadF(rdram, cam + kLcsCamPitch);
            const float along[3] = {-std::cos(yaw) * std::cos(pitch), -std::sin(yaw) * std::cos(pitch), std::sin(pitch)};
            const float above[3] = {std::cos(yaw) * std::sin(pitch), std::sin(yaw) * std::sin(pitch), std::cos(pitch)};
            const float same = along[0] * front[0] + along[1] * front[1] + along[2] * front[2];
            static const bool s_log = std::getenv("PS2X_FREE_AIM_LOG") != nullptr;
            if (static uint32_t s_n = 0; s_log && (s_n++ % 10u) == 0u)
                std::fprintf(stderr, "[freeaim] view off the angles by %.4f room %.2f pitch %.3f\n", std::acos(std::clamp(same, -1.0f, 1.0f)), aim.room, pitch);
            if (same > 0.9f) // not while it turns to another view
            {
                for (int i = 0; i < 3; ++i)
                {
                    front[i] += (along[i] - front[i]) * b;
                    up[i] += (above[i] - up[i]) * b;
                }
                right[0] = front[1] * up[2] - front[2] * up[1];
                right[1] = front[2] * up[0] - front[0] * up[2];
                right[2] = front[0] * up[1] - front[1] * up[0];
                const float size = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
                for (float &v : right)
                    v /= size;
            }
        }
        lcsRotateAxis(front, right, b * kTiltUp);
        lcsRotateAxis(up, right, b * kTiltUp);
        constexpr float kRight = 0.45f, kUp = -0.25f, kIn = 0.35f;
        float offset[3];
        for (int i = 0; i < 3; ++i)
            offset[i] = b * (kRight * right[i] + kUp * up[i] + kIn * front[i]);
        aimOffsetRoom(rdram, ctx, runtime, &lcsLineOfSightBlocked, lcsPlayerPed(rdram), source, offset, aim.room);
        for (float &v : offset)
            v *= aim.room;
        for (float *v : {source, copy})
            for (int i = 0; i < 3; ++i)
                v[i] += offset[i];
        for (int f = 0; f < 4; ++f)
            std::memcpy(aim.written[f], fields[f], 12);
        aim.offsetCam = cam;
    }

    // The crosshair ray, from the (offset) camera through the screen centre,
    // against buildings, vehicles, peds and objects (not the player).
    void lcsFreeAimMeasure(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam)
    {
        LcsFreeAim &aim = g_lcsFreeAim;
        float source[3], front[3];
        std::memcpy(source, rdram + cam + kLcsCamVectors + 0x10u, 12);
        std::memcpy(front, rdram + cam + kLcsCamVectors, 12);
        const float length = std::sqrt(front[0] * front[0] + front[1] * front[1] + front[2] * front[2]);
        if (!(length > 1e-4f) || !std::isfinite(length + source[0] + source[1] + source[2]))
            return;
        constexpr float kReach = 150.0f;
        float start[3], far[3], hit[3];
        aimRayStart(rdram, ctx, runtime, &lcsLineOfSightBlocked, lcsPlayerPed(rdram), source, front, length, start);
        for (int i = 0; i < 3; ++i)
            far[i] = start[i] + front[i] / length * kReach;
        const bool blocked = lcsLineOfSightBlocked(rdram, ctx, runtime, start, far, lcsPlayerPed(rdram), hit, true);
        std::memcpy(aim.aimPoint, blocked ? hit : far, sizeof(aim.aimPoint));
        aimPosePoint(rdram, lcsPlayerPed(rdram), source, front, length, aim.aimPoint, aim.posePoint);
        aim.aimValid = true;
        aim.aimFrame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
    }

    // Turns a player instant-hit shot by the rotation that takes the ped's
    // facing to the crosshair point; writes the end point (a1) in place, which
    // both the impact and the tracer are built from.
    void lcsFreeAimShot(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const LcsFreeAim &aim = g_lcsFreeAim;
        static const bool s_log = std::getenv("PS2X_FREE_AIM_LOG") != nullptr;
        auto skip = [&](const char *why)
        {
            if (s_log)
                std::fprintf(stderr, "[freeaim] f=%llu shot left alone: %s\n",
                             (unsigned long long)g_ps2PresentedFrameCounter.load(std::memory_order_relaxed), why);
        };
        if (!aim.held || !aim.aimValid || !runtime->padBackend().freeAimHeld())
            return skip(!aim.held ? "not aiming" : !aim.aimValid ? "no aim point" : "aim released");
        const uint64_t frame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed);
        if (frame > aim.aimFrame + 8u)
            return skip("aim point stale");
        const uint32_t sp = getRegU32(ctx, 29);
        if (sp + 0x34u > PS2_RAM_SIZE)
            return;
        const uint32_t outer = vcsRead32(rdram, sp + 0x30u);
        if (outer < 0x002A4BF8u || outer >= 0x002A5D30u)
            return; // not FireInstantHit
        const uint32_t ped = lcsPlayerPed(rdram);
        if (ped == 0u || getRegU32(ctx, 19) != ped)
            return; // someone else's shot
        const uint32_t p1 = getRegU32(ctx, 4), p2 = getRegU32(ctx, 5);
        if (p1 < 0x1000u || p1 + 12u > PS2_RAM_SIZE || p2 < 0x1000u || p2 + 12u > PS2_RAM_SIZE)
            return;
        float from[3], to[3], facing[3];
        std::memcpy(from, rdram + p1, 12);
        std::memcpy(to, rdram + p2, 12);
        std::memcpy(facing, rdram + ped + 0x10u, 12); // the ped matrix's forward
        // In the aiming pose the shot is made at the aim entity instead.
        const uint32_t entity = vcsRead32(rdram, ped + 0xCC0u);
        if (vcsRead32(rdram, ped + 0xCBCu) != 0u && entity >= 0x00100000u && entity + 0x40u <= PS2_RAM_SIZE &&
            vcsRead32(rdram, ped + 0x6BCu) == entity)
            for (uint32_t i = 0; i < 3u; ++i)
                facing[i] = lcsReadF(rdram, entity + 0x30u + i * 4u) - from[i];
        auto normalize = [](float v[3])
        {
            const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (!(l > 1e-5f) || !std::isfinite(l))
                return false;
            for (int i = 0; i < 3; ++i)
                v[i] /= l;
            return true;
        };
        const float *const at = aimShotPoint(from, facing, aim.aimPoint, aim.posePoint);
        float want[3] = {at[0] - from[0], at[1] - from[1], at[2] - from[2]};
        float shot[3] = {to[0] - from[0], to[1] - from[1], to[2] - from[2]};
        if (!normalize(want) || !normalize(facing))
            return;
        const float c = facing[0] * want[0] + facing[1] * want[1] + facing[2] * want[2];
        if (!(c > 0.0f)) // more than 90 degrees off: the ped has not turned yet
            return skip("more than 90 degrees from the ped's facing");
        // Rodrigues with k = facing x want: v' = v c + k x v + k (k.v) / (1 + c).
        const float k[3] = {facing[1] * want[2] - facing[2] * want[1], facing[2] * want[0] - facing[0] * want[2],
                            facing[0] * want[1] - facing[1] * want[0]};
        const float kv = k[0] * shot[0] + k[1] * shot[1] + k[2] * shot[2];
        const float kxv[3] = {k[1] * shot[2] - k[2] * shot[1], k[2] * shot[0] - k[0] * shot[2], k[0] * shot[1] - k[1] * shot[0]};
        float out[3];
        for (int i = 0; i < 3; ++i)
            out[i] = from[i] + shot[i] * c + kxv[i] + k[i] * kv / (1.0f + c);
        if (std::isfinite(out[0] + out[1] + out[2]))
            std::memcpy(rdram + p2, out, 12);
        if (s_log)
            std::fprintf(stderr, "[freeaim] f=%llu shot from=(%.2f,%.2f,%.2f) to=(%.2f,%.2f,%.2f) -> (%.2f,%.2f,%.2f) aim=(%.2f,%.2f,%.2f)\n",
                         (unsigned long long)frame, from[0], from[1], from[2], to[0], to[1], to[2], out[0], out[1], out[2],
                         aim.aimPoint[0], aim.aimPoint[1], aim.aimPoint[2]);
    }

    // The aiming pose. LCS has a free aim of its own (a tap while targeting):
    // the player's "point gun at" entity (+0x6BC) is then an invisible one
    // (+0xCC0), +0xCBC is set, and the game raises the gun in that weapon's own
    // pose, tilts the arms at the entity, and shoots at it. Our free aim turns
    // that mode on, keeps the entity on the crosshair, and keeps our camera.
    // Two-handed guns root the player in this mode, so they are held ready
    // while the player walks, and raised again when they stop.
    bool lcsAiming(const uint8_t *rdram, PS2Runtime *runtime)
    {
        static const bool s_off = std::getenv("PS2X_NO_AIM_POSE") != nullptr;
        const LcsFreeAim &aim = g_lcsFreeAim;
        if (s_off || !aim.held || !aim.aimValid || !runtime->padBackend().freeAimHeld() || !lcsFreeAimWeapon(rdram))
            return false;
        if (g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) > aim.aimFrame + 8u)
            return false; // another camera took over
        return lcsPlayerPed(rdram) != 0u;
    }

    bool lcsAimPose(const uint8_t *rdram, PS2Runtime *runtime)
    {
        if (!lcsAiming(rdram, runtime))
            return false;
        const uint32_t ped = lcsPlayerPed(rdram);
        if (rdram[ped + 0xB64u] != rdram[ped + 0x6B8u])
            return false; // changing weapons: lower this one first
        if (aimPoseDropped(runtime, vcsRead32(rdram, ped + 0x34Cu), vcsRead32(rdram, ped + 0xCBCu) != 0u))
            return false;
        // CWeaponInfo::GetWeaponInfo (0x34F2F0): 0x70 bytes each; +0x6C flags,
        // 0x80 = aims with one arm.
        const int slot = static_cast<int8_t>(rdram[ped + 0x6B8u]);
        const uint32_t type = vcsRead32(rdram, ped + 0x594u + static_cast<uint32_t>(slot) * 0x1Cu);
        const uint32_t info = vcsRead32(rdram, vcsRead32(rdram, 0x003D9B48u) + 4u) + type * 0x70u;
        if (info < 0x00100000u || info + 0x70u > PS2_RAM_SIZE)
            return false;
        const uint32_t flags = vcsRead32(rdram, info + 0x6Cu); // 0x40: can be aimed at all (not the rocket launcher)
        g_aimTwoHanded = (flags & 0x80u) == 0u;
        return (flags & 0x40u) != 0u;
    }

    // The follow camera is dragged along behind the player, so a step to the
    // side swings the view (and the crosshair) round. While aiming the
    // camera takes the player's steps instead: only the player turns the view.
    void lcsAimCarryCam(uint8_t *rdram, PS2Runtime *runtime, uint32_t cam, uint32_t ped)
    {
        static float s_at[3] = {};
        static bool s_known = false;
        float at[3];
        std::memcpy(at, rdram + ped + 0x30u, 12);
        const float dx = at[0] - s_at[0], dy = at[1] - s_at[1];
        if (s_known && (lcsAiming(rdram, runtime) || footFacesCamera()) && dx * dx + dy * dy < 1.0f) // (not a teleport)
            for (uint32_t offset : {0x220u, 0x230u}) // where the mode was, for its next angle
            {
                lcsWriteF(rdram, cam + offset, lcsReadF(rdram, cam + offset) + dx);
                lcsWriteF(rdram, cam + offset + 4u, lcsReadF(rdram, cam + offset + 4u) + dy);
            }
        std::memcpy(s_at, at, 12);
        s_known = std::isfinite(at[0] + at[1]);
    }

    PS2Runtime::RecompiledFunction g_lcsOrigTargetHeld = nullptr, g_lcsOrigFreeAimTap = nullptr,
                                   g_lcsOrigWeaponCamera = nullptr, g_lcsOrigMoveAimEntity = nullptr,
                                   g_lcsOrigAimMarks = nullptr, g_lcsOrigAimRoots = nullptr,
                                   g_lcsOrigMouseCamera = nullptr, g_lcsOrigMoveGroup = nullptr,
                                   g_lcsOrigChangeWeapon = nullptr,
                                   g_lcsReapplyMoveAnims = nullptr;

    void lcsReturn(R5900Context *ctx, uint32_t value)
    {
        setReturnU32(ctx, value);
        ctx->pc = getRegU32(ctx, 31);
    }

    void lcsTargetHeld(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (lcsAimPose(rdram, runtime))
            return lcsReturn(ctx, 1u);
        g_lcsOrigTargetHeld(rdram, ctx, runtime);
    }

    void lcsFreeAimTap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (lcsAimPose(rdram, runtime))
            return lcsReturn(ctx, 1u);
        g_lcsOrigFreeAimTap(rdram, ctx, runtime);
    }

    // CCamera::SetNewPlayerWeaponMode: the lock-on camera from ProcessPlayerWeapon.
    void lcsWeaponCamera(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 31) == 0x0034BB48u && lcsAimPose(rdram, runtime))
            return lcsReturn(ctx, 0u);
        g_lcsOrigWeaponCamera(rdram, ctx, runtime);
    }

    // The step that moves the invisible entity with the stick.
    void lcsMoveAimEntity(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!lcsAimPose(rdram, runtime))
            return g_lcsOrigMoveAimEntity(rdram, ctx, runtime);
        const uint32_t ped = getRegU32(ctx, 4);
        const uint32_t entity = ped + 0xCC4u <= PS2_RAM_SIZE ? vcsRead32(rdram, ped + 0xCC0u) : 0u;
        if (entity >= 0x00100000u && entity + 0x40u <= PS2_RAM_SIZE)
            std::memcpy(rdram + entity + 0x30u, g_lcsFreeAim.posePoint, 12);
        lcsReturn(ctx, 0u);
    }

    // CWeaponEffects::Render: the lock-on mark; the crosshair is ours.
    void lcsAimMarks(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (lcsAimPose(rdram, runtime))
            return lcsReturn(ctx, 0u);
        g_lcsOrigAimMarks(rdram, ctx, runtime);
    }

    // "The stick does not move the player" while its own free aim is on.
    void lcsAimRoots(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (lcsAimPose(rdram, runtime))
            return lcsReturn(ctx, 0u);
        g_lcsOrigAimRoots(rdram, ctx, runtime);
    }

    // RtQuatRotate, from the step that turns the thighs (0x1D5D00, 0x1D5D20).
    PS2Runtime::RecompiledFunction g_lcsOrigTurnBone = nullptr;
    void lcsTurnBone(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // (quaternion, axis, how; degrees)
    {
        const uint32_t returnPc = getRegU32(ctx, 31);
        if ((returnPc == 0x001D5D00u || returnPc == 0x001D5D20u) && footFacesCamera() && !lcsAiming(rdram, runtime))
            if (const uint32_t ped = lcsPlayerPed(rdram);
                ped != 0u && g_footTurn.thigh(rdram, vcsRead32(rdram, ped + 0x50u), getRegU32(ctx, 4), ctx->f[12] / 57.29578f,
                                              returnPc == 0x001D5D00u, 3u, 0xCCu))
                return lcsReturn(ctx, getRegU32(ctx, 4));
        g_lcsOrigTurnBone(rdram, ctx, runtime);
    }

    // CCam::Using3rdPersonMouseCam, asked by CPlayerPed::ProcessControl
    // (returns to 0x347B10; the walk that keeps facing the camera) and by the
    // step that moves the ped (0x1D5A28; along the stick, not the heading).
    void lcsMouseCamera(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if ((getRegU32(ctx, 31) == 0x00347B10u || getRegU32(ctx, 31) == 0x001D5A28u) && lcsAiming(rdram, runtime))
            return lcsReturn(ctx, 1u);
        // As in vcsMouseCamera.
        const uint32_t cam = getRegU32(ctx, 4), returnPc = getRegU32(ctx, 31), ped = lcsPlayerPed(rdram);
        if ((returnPc == 0x00347B10u || returnPc == 0x001D5A28u) && ps2HostSettings().footCamera == kFootFaces && ped != 0u &&
            cam + 0x44u <= PS2_RAM_SIZE && static_cast<int16_t>(vcsRead32(rdram, cam + 0x40u)) == 4 && vcsRead32(rdram, ped + 0x6BCu) == 0u)
        {
            if (returnPc == 0x00347B10u)
                g_footFacesFrame = g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) + 1u;
            return lcsReturn(ctx, 1u);
        }
        g_lcsOrigMouseCamera(rdram, ctx, runtime);
    }

    // The step that picks another weapon does nothing while there is a target
    // (or its button is still held from one, $gp+0x2144): it does not see ours.
    void lcsChangeWeapon(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ped = getRegU32(ctx, 4), returnPc = getRegU32(ctx, 31);
        const uint32_t target = ped != 0u && ped == lcsPlayerPed(rdram) && lcsAimPose(rdram, runtime)
                                    ? vcsRead32(rdram, ped + 0x6BCu) : 0u;
        const bool ours = target != 0u && target == vcsRead32(rdram, ped + 0xCC0u);
        if (ours)
        {
            vcsWrite32(rdram, ped + 0x6BCu, 0u);
            vcsWrite32(rdram, getRegU32(ctx, 28) + 0x2144u, 0u);
        }
        g_lcsOrigChangeWeapon(rdram, ctx, runtime);
        if (ours && ctx->pc == returnPc && vcsRead32(rdram, ped + 0x6BCu) == 0u)
            vcsWrite32(rdram, ped + 0x6BCu, target);
    }

    float lcsAimHeading(const uint8_t *rdram)
    {
        const float yaw = lcsReadF(rdram, g_lcsFreeAim.pedCam + kLcsCamYaw); // the view's (see lcsFreeAimOffsetCam)
        return std::atan2(std::cos(yaw), -std::sin(yaw));
    }

    bool lcsSixty()
    {
        static const char *s_env = std::getenv("PS2X_LCS_60FPS") ? std::getenv("PS2X_LCS_60FPS") : std::getenv("PS2X_60FPS"); // as in lcsVBlankCounter60
        return s_env != nullptr ? std::atoi(s_env) != 0 : ps2HostSettings().fps60;
    }

    // See missionSteps60. Before the scripts run (0x10A288, once a pass).
    PS2Runtime::RecompiledFunction g_lcsOrigRunScripts = nullptr;
    void lcsRunScripts(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
#include "script_steps_lcs.inc"
        constexpr uint32_t kScriptFile = 8u, kMission = 0x42946u, kMissionSpace = 0x10000u; // the file's first 8 bytes are not loaded
        static bool s_odd = false;
        s_odd = !s_odd;
        if (const uint32_t space = vcsRead32(rdram, 0x003CF0F4u); space >= 0x00100000u && space + kMission + kMissionSpace <= PS2_RAM_SIZE)
        {
            missionSteps60(rdram + space - kScriptFile, kMainScript, lcsSixty(), s_odd);
            missionSteps60(rdram + space + kMission, kMissions, lcsSixty(), s_odd);
        }
        g_lcsOrigRunScripts(rdram, ctx, runtime);
    }

    // The script commands that turn an object to an angle (0x352) or slide it
    // to a place (0x353) move it by their last numbers each time they run, and
    // every script runs them once a pass: doors and gates took half the time at
    // 60 fps. The numbers are read by 0x1094C8 into 0x3DF320.
    PS2Runtime::RecompiledFunction g_lcsOrigCollect = nullptr;
    void lcsCollect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kTurn = 0x002265E4u, kSlide = 0x00226A18u, kNumbers = 0x003DF320u;
        const uint32_t returnPc = getRegU32(ctx, 31);
        g_lcsOrigCollect(rdram, ctx, runtime);
        if ((returnPc != kTurn && returnPc != kSlide) || ctx->pc != returnPc || !lcsSixty())
            return;
        for (uint32_t i = returnPc == kTurn ? 2u : 4u; i <= (returnPc == kTurn ? 2u : 6u); ++i)
            lcsWriteF(rdram, kNumbers + 4u * i, lcsReadF(rdram, kNumbers + 4u * i) * 0.5f);
    }

    // The taxi's script asks for somebody anywhere on the island (0x25FAEC),
    // marks them, and drops anyone more than 70 units away the next moment.
    // With two such people it went back and forth between them: the marker and
    // the GPS line flickered, and a fare further down the list was never found.
    // More likely with people made further away. Only people in reach are
    // offered to that script (the area test of that search, 0x2D3708).
    PS2Runtime::RecompiledFunction g_lcsOrigInArea = nullptr;
    void lcsInArea(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kSearchReturn = 0x0025FCB8u;
        if (getRegU32(ctx, 31) == kSearchReturn)
        {
            const uint32_t script = getRegU32(ctx, 19), at = getRegU32(ctx, 5), ped = lcsPlayerPed(rdram);
            if (ped != 0u && script >= 0x1000u && script + 0x18u <= PS2_RAM_SIZE && at >= 0x1000u && at + 8u <= PS2_RAM_SIZE &&
                std::memcmp(rdram + script + 0x10u, "taxidr", 7) == 0)
            {
                const uint32_t vehicle = lcsPlayerVehicle(rdram), from = vehicle != 0u ? vehicle : ped;
                if (std::fabs(lcsReadF(rdram, at) - lcsReadF(rdram, from + 0x30u)) > 65.0f ||
                    std::fabs(lcsReadF(rdram, at + 4u) - lcsReadF(rdram, from + 0x34u)) > 65.0f)
                {
                    setReturnU32(ctx, 0u);
                    ctx->pc = kSearchReturn;
                    return;
                }
            }
        }
        g_lcsOrigInArea(rdram, ctx, runtime);
    }

    // Picks the player's walking animations by weapon (ped +0x2E8; the back
    // walk of the PC games is still there, playerback 0x36), and the body's
    // turn while aiming (see AimWalk): after the step that faces the camera.
    void lcsMoveGroup(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ped = getRegU32(ctx, 4);
        if (g_lcsReapplyMoveAnims != nullptr && ped != 0u && ped == lcsPlayerPed(rdram) &&
            runtime->padBackend().movingInput() && lcsAiming(rdram, runtime))
        {
            g_aimWalk.step(lcsReadF(rdram, ped + 0xC74u), g_aimTwoHanded);
            if (lcsAimPose(rdram, runtime) && g_aimTwoHanded)
                storiesAimFreeLegs(rdram, vcsRead32(rdram, ped + 0x50u), kLcsAimAnim);
            if (const float heading = std::remainder(lcsAimHeading(rdram) + g_aimWalk.turn, 6.2831853f); std::isfinite(heading))
                for (uint32_t off : {kLcsPedHeading, kLcsPedHeadingWanted})
                    lcsWriteF(rdram, ped + off, heading);
            if (g_aimWalk.back)
            {
                if (vcsRead32(rdram, ped + 0x2E8u) == 0x36u)
                    return lcsReturn(ctx, 0u);
                vcsWrite32(rdram, ped + 0x2E8u, 0x36u);
                g_lcsReapplyMoveAnims(rdram, ctx, runtime); // (ped), returns to our caller
                return;
            }
        }
        else if (g_lcsReapplyMoveAnims != nullptr && ped != 0u && ped == lcsPlayerPed(rdram) && footFacesCamera() &&
                 runtime->padBackend().movingInput())
        {
            footStopping(0u, 0x36u, true);
            const int slot = static_cast<int8_t>(rdram[ped + 0x6B8u]);
            const uint32_t weapon = slot >= 0 ? vcsRead32(rdram, ped + 0x594u + static_cast<uint32_t>(slot) * 0x1Cu) : 0u;
            if (const uint32_t group = footSideSteps(lcsReadF(rdram, ped + 0xC74u), 0x36u, weapon == 30u))
            {
                if (vcsRead32(rdram, ped + 0x2E8u) == group)
                    return lcsReturn(ctx, 0u);
                vcsWrite32(rdram, ped + 0x2E8u, group);
                g_lcsReapplyMoveAnims(rdram, ctx, runtime);
                return;
            }
        }
        else if (ped != 0u && ped == lcsPlayerPed(rdram) && footFacesCamera() && footStopping(vcsRead32(rdram, ped + 0x2E8u), 0x36u, false))
            return lcsReturn(ctx, 0u);
        g_lcsOrigMoveGroup(rdram, ctx, runtime);
    }

    // Walking with a two-handed gun up (see vcsFindAnim, vcsFaceTarget and
    // vcsUpdateAnims): the walk is not faded out, the player is not turned to
    // the target, and the spine makes up for the walk's hips.
    PS2Runtime::RecompiledFunction g_lcsOrigFindAnim = nullptr, g_lcsOrigFaceTarget = nullptr, g_lcsOrigUpdateAnims = nullptr;
    void lcsFindAnim(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // (model, number)
    {
        if (getRegU32(ctx, 31) == 0x001BA794u && runtime->padBackend().movingInput())
            if (const uint32_t ped = lcsPlayerPed(rdram);
                ped != 0u && vcsRead32(rdram, ped + 0x50u) == getRegU32(ctx, 4) && lcsAimPose(rdram, runtime))
                return lcsReturn(ctx, 0u);
        g_lcsOrigFindAnim(rdram, ctx, runtime);
    }

    void lcsFaceTarget(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 4) == lcsPlayerPed(rdram) && lcsAimPose(rdram, runtime))
            return lcsReturn(ctx, 0u);
        g_lcsOrigFaceTarget(rdram, ctx, runtime);
    }

    void lcsUpdateAnims(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t model = getRegU32(ctx, 4), returnPc = getRegU32(ctx, 31);
        const uint32_t ped = g_lcsFreeAim.held ? lcsPlayerPed(rdram) : 0u;
        if (ped != 0u && vcsRead32(rdram, ped + 0x50u) == model)
            storiesAimTrace(rdram, model, kLcsAimAnim, runtime, "drawn");
        const bool ours = ped != 0u && vcsRead32(rdram, ped + 0x50u) == model;
        if (ours)
            runtime->eeScheduler().beginHostCall(); // whole: cut short, the turn below was missing for a frame
        g_lcsOrigUpdateAnims(rdram, ctx, runtime);
        if (ours)
            runtime->eeScheduler().endHostCall();
        if (ours && ctx->pc == returnPc)
        {
            storiesAimTurnSpine(rdram, model, kLcsAimAnim);
            storiesAimTrace(rdram, model, kLcsAimAnim, runtime, "after");
        }
    }

    PS2Runtime::RecompiledFunction g_lcsOrigPointGun = nullptr;
    void lcsPointGun(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ped = lcsPlayerPed(rdram);
        if (ped == 0u || getRegU32(ctx, 4) != ped + kLcsAimIk.ik || !g_lcsFreeAim.held)
            return g_lcsOrigPointGun(rdram, ctx, runtime);
        storiesPointGun(rdram, ctx, runtime, ped, kLcsAimAnim, kLcsAimIk, lcsAimHeading(rdram), g_lcsOrigPointGun);
    }

    // The way walked: (ped, heading) plus the stick's angle (see vcsWalkWay).
    PS2Runtime::RecompiledFunction g_lcsOrigWalkWay = nullptr;
    void lcsWalkWay(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t returnPc = getRegU32(ctx, 31);
        const float heading = ctx->f[12];
        const bool ours = returnPc == 0x001D5A5Cu && getRegU32(ctx, 4) == lcsPlayerPed(rdram) && lcsAiming(rdram, runtime);
        if (ours)
            ctx->f[12] -= g_aimWalk.turn;
        g_lcsOrigWalkWay(rdram, ctx, runtime);
        if (ours && ctx->pc == returnPc)
            ctx->f[0] = g_aimWalk.walkedWay(ctx->f[0], heading);
    }

    // The ped's step from its walking animation (0x1D5830, asks the above).
    PS2Runtime::RecompiledFunction g_lcsOrigWalkStep = nullptr;
    void lcsWalkStep(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ped = getRegU32(ctx, 4);
        if (ped == 0u || ped != lcsPlayerPed(rdram) || !lcsAiming(rdram, runtime))
            return g_lcsOrigWalkStep(rdram, ctx, runtime);
        g_aimWalk.walked = false;
        runtime->eeScheduler().beginHostCall(); // whole: the step is put right after it
        g_lcsOrigWalkStep(rdram, ctx, runtime);
        runtime->eeScheduler().endHostCall();
        g_aimWalk.moved(rdram, ped + 0x4D8u);
    }

    void lcsLineOfSightHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 31) == 0x002B0C18u)
            lcsFreeAimShot(rdram, ctx, runtime);
        else if (getRegU32(ctx, 31) == 0x002834BCu && g_lcsFollowSlides) // the follow camera's line from the player
            for (const int kind : {9, 10, 11})                           // vehicles, people, objects
                SET_GPR_U32(ctx, kind, 0u);
        g_lcsOrigLineOfSight(rdram, ctx, runtime);
    }

    void lcsAfterCamProcess(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        lcsRecoverIgnore(rdram);
        const uint32_t cam = getRegU32(ctx, 4);
        const bool rotated = std::exchange(g_lcsCarLook.pending, false) && cam == g_lcsCarLook.cam;
        if (rotated)
        {
            const uint32_t target = cam + kLcsCamTarget + 4u <= PS2_RAM_SIZE ? vcsRead32(rdram, cam + kLcsCamTarget) : 0u;
            if (target >= 0x00100000u && target + 0x40u <= PS2_RAM_SIZE)
                g_lcsCarLook.view.update(reinterpret_cast<const float *>(rdram + cam + kLcsCamVectors),
                                         reinterpret_cast<const float *>(rdram + cam + kLcsCamVectors + 0x10u),
                                         reinterpret_cast<const float *>(rdram + target + 0x30u), g_lcsCarLook.side.active,
                                         g_lcsCarLook.yaw, g_lcsCarLook.pitch);
            lcsRotateVehicleCam(rdram, cam);
        }
        if (FILE *log = lcsCarLookLog(); log != nullptr && cam + kLcsCamVectors + kLcsCamVectorsSize <= PS2_RAM_SIZE)
        {
            const float *v = reinterpret_cast<const float *>(rdram + cam + kLcsCamVectors);
            const uint32_t ped = lcsPlayerPed(rdram);
            const float none[3] = {}, *at = ped != 0u ? reinterpret_cast<const float *>(rdram + ped + 0x30u) : none;
            std::fprintf(log, "f=%llu v=%llu cam=0x%x rotated=%d front=(%.3f,%.3f,%.3f) src=(%.2f,%.2f,%.2f) player=(%.1f,%.1f,%.1f) vehicle=0x%x\n",
                         (unsigned long long)g_ps2PresentedFrameCounter.load(std::memory_order_relaxed),
                         (unsigned long long)runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed), cam, rotated ? 1 : 0,
                         v[0], v[1], v[2], v[4], v[5], v[6], at[0], at[1], at[2], lcsPlayerVehicle(rdram));
        }
        const bool aiming = std::exchange(g_lcsFreeAim.pending, false) && !rotated && cam != 0u &&
                            cam == g_lcsFreeAim.pedCam && g_lcsFreeAim.blend > 0.0f;
        if (aiming)
            lcsFreeAimOffsetCam(rdram, ctx, runtime, cam);
        g_lcsOrigAfterCamProcess(rdram, ctx, runtime);
        // The camera this frame will be drawn with, stamped into the VIF1
        // stream order (as vcsPushFrameCamera does) so the display copy pairs
        // each picture with its own camera - frame interpolation needs it.
        {
            const Ps2CameraState state = lcsReadCamera(rdram);
            if (state.valid)
                ps2CameraStreamPush(state);
        }
        if (aiming && g_lcsFreeAim.held)
            lcsFreeAimMeasure(rdram, ctx, runtime, cam);
        else if (!g_lcsFreeAim.held)
            g_lcsFreeAim.aimValid = false;
        // After the game's own processing: the raycast is a guest call that
        // can yield.
        if (rotated)
            lcsMeasureCarWall(rdram, ctx, runtime, cam);
    }

    // Draw distance (F2 > Display > View), as in VCS. Two parts:
    //  - view distance: the scene camera's far clip, set every frame by
    //    RwCameraSetFarClipPlane (0x1006A0, matched to VCS 0x18F400 byte for
    //    byte) from the call at 0x1F5DD8 (Scene.camera, the time cycle's far
    //    clip). Only that caller is scaled; the others are fixed 1000/2000
    //    values for special cameras.
    //  - detail distance: CCamera::Process writes LODDistMultiplier
    //    (70 / FOV * 4/3) at TheCamera + 0x170 (0x291AAC/0x291AC0) every frame;
    //    it is scaled at the scene far-clip call, which comes after it.
    // ------------------------------------------------- radio: Custom Soundtracks
    // The player's vehicle keeps its station at +0x2A0: 0..9 are the ten
    // stations, 10 the silent slot (the pending L1 step, gp-0x6760 =
    // 0x3D0790, is applied at 0x16A22C as (station + step) mod 11). As in VCS,
    // the silent slot is our Custom Soundtracks station: the music folder plays
    // there, and its "Radio Off" GXT name reads "Custom" - except while the
    // runtime's own radio switch (hold D-pad Down / M) is off, when the game is
    // re-tuned to that slot once and keeps its real name.
    constexpr uint32_t kLcsRadioField = 0x2A0u;
    constexpr uint8_t kLcsSilentSlot = 10u;
    // ---------------------------------------------------------------- prompts
    // The button glyphs Liberty City Stories itself uploads, captured from a
    // live run (the dump names an upload <tex0hash>-<cluthash>-<tex0bits>).
    // The replacement pipeline keys on exactly that name, so a texture here is
    // swapped for the host's glyph of whichever button it reaches.
    //
    // Separate 16x16 tiles are what the pause menu's legend and the dialogs
    // draw; the HUD tutorial prompts live as cells in the font atlases below.
    // (There is no separate circle tile: the menu never shows it.)
    const Ps2PromptTextureArt kLcsPromptTextures[] = {
        {"04b0fbf6eba64679-ce13bc31d28273c4-00001114.png", 14}, // Cross
        {"78b5342568a073b0-b351d9fb58cfa8d9-00001113.png", 12}, // Triangle
        {"063b3b49e8c2b6d2-2804086ede69f1bf-00001114.png", 4},  // D-pad Up
        {"067bef7bfc2f3134-3d42397e72d32775-00001114.png", 6},  // D-pad Down
        {"cdba748fbab26c67-5eb70b9e3b4b21b3-00001114.png", 7},  // D-pad Left
        {"758800ad4315eba6-4c580eee904204bb-00001114.png", 5},  // D-pad Right
        {"bde2c5160e43d599-691ab4a947dbf0b9-00001114.png", 15}, // Square
        {"b186c527e1c47076-a9b7a7fca4593171-00001114.png", 10}, // L1 (map zoom)
        {"256c2f68e5dceb63-c617938e5d1b4a12-00001114.png", 11}, // R1 (map zoom)
    };

    // Both 256x256 font atlases put the face buttons and the page arrows on
    // their last row at a 16 px pitch (the coloured atlases' glyphs sit two
    // pixels in because of their glow, so the cells are the pitch, not the ink).
    const Ps2PromptSheetCell kLcsFontCells[] = {
        {0, 239, 16, 16, 12},  // triangle
        {16, 239, 16, 16, 15}, // square
        {32, 239, 16, 16, 14}, // cross
        {48, 239, 16, 16, 13}, // circle
        {64, 239, 16, 16, 7},  // page left
        {80, 239, 16, 16, 6},  // page down
        {96, 239, 16, 16, 5},  // page right
    };
    // Free cells for the help texts' other keys and buttons (kLcsHelpCodes).
    const Ps2PromptSheetCell kLcsKeyCells[] = {
        {112, 239, 16, 16, 0}, {160, 239, 16, 16, 0},
        {176, 239, 16, 16, 0}, {192, 239, 16, 16, 0}, {208, 239, 16, 16, 0}, {224, 239, 16, 16, 0},
        {240, 239, 16, 16, 0}, {0, 200, 16, 20, 0},   {16, 200, 16, 20, 0},  {32, 200, 16, 20, 0},
        {48, 200, 16, 20, 0},  {64, 200, 16, 20, 0},  {80, 200, 16, 20, 0},  {96, 200, 16, 20, 0},
        {128, 200, 16, 20, 0}, {144, 200, 16, 20, 0},
    };
    const Ps2PromptSheetArt kLcsPromptSheets[] = {
        {"59b8327de0f05f67-9be6429a8fe9ca57-00002214.png", kLcsFontCells,
         sizeof(kLcsFontCells) / sizeof(kLcsFontCells[0]), kLcsKeyCells, sizeof(kLcsKeyCells) / sizeof(kLcsKeyCells[0])},
        {"c66cfb5f7143099a-b4c6dc072d1649c0-00002214.png", kLcsFontCells,
         sizeof(kLcsFontCells) / sizeof(kLcsFontCells[0]), kLcsKeyCells, sizeof(kLcsKeyCells) / sizeof(kLcsKeyCells[0])},
    };
    const Ps2PromptArtTables kLcsPromptTables{
        kLcsPromptTextures, sizeof(kLcsPromptTextures) / sizeof(kLcsPromptTextures[0]), kLcsPromptSheets,
        sizeof(kLcsPromptSheets) / sizeof(kLcsPromptSheets[0]), 0.82f};

    constexpr uint32_t kLcsPauseMenuOpen = 0x003D9CB4u; // 1 while the pause menu is up
    constexpr uint32_t kLcsCutsceneRunning = 0x003D70CCu; // nonzero during in-engine cutscenes
    std::atomic<uint32_t> g_lcsRadioStation{0xFFu};

    // The radio's per-frame update (0x1684D0, a0 = the music manager). An L1
    // press adds 1 to the pending step (0x3D0790) and sets manager+4 = 1,
    // which makes the game apply it (and show the station pop-up).
    // "Next station just pressed" (0x171D28, the L1 check). The radio update
    // asks it at 0x1685D0 (enter the change block) and 0x16863C (+1 = next,
    // else +10 = previous). Radio Off answers "pressed" to both once, with the
    // pending step pre-set, so the game re-tunes - audio, pop-up and all - by
    // its own L1 path in a single jump.
    PS2Runtime::RecompiledFunction g_lcsOrigNextStationPressed = nullptr;
    std::atomic<bool> g_lcsForceNextStation{false};

    void lcsNextStationPressed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = getRegU32(ctx, 31);
        g_lcsOrigNextStationPressed(rdram, ctx, runtime);
        if (g_lcsForceNextStation.load(std::memory_order_relaxed) && (ra == 0x001685D8u || ra == 0x00168644u))
        {
            setReturnU32(ctx, 1u);
            if (ra == 0x00168644u)
                g_lcsForceNextStation.store(false, std::memory_order_relaxed);
        }
    }

    // A driver who drowns in a sinking vehicle fades the music out: 4 off its
    // volume (0x003DF587) a frame once the health is under 30 (0x00127458). The
    // game asks who is driving only to skip some vehicles, so any driver's
    // death silenced the player's radio, until the pause menu or a screen fade
    // set the volume again. Only the player's own drowning may.
    PS2Runtime::RecompiledFunction g_lcsOrigSetMusicVolume = nullptr;

    void lcsSetMusicVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kDrowningReturn = 0x00127978u, kDriver = 0x1F8u, kPedType = 0x560u;
        const uint32_t ra = getRegU32(ctx, 31);
        if (ra == kDrowningReturn)
        {
            const uint32_t vehicle = getRegU32(ctx, 19); // $s3 in 0x00127458
            const uint32_t driver = vcsRead32(rdram, vehicle + kDriver);
            if (vcsRead32(rdram, driver + kPedType) != 0u) // 0: the player
            {
                static bool s_told = false;
                if (!s_told)
                    std::cerr << "[radio] another driver is drowning: the music keeps its volume" << std::endl;
                s_told = true;
                ctx->pc = ra;
                return;
            }
        }
        g_lcsOrigSetMusicVolume(rdram, ctx, runtime);
    }

    uint32_t lcsPlayerVehicle(const uint8_t *rdram)
    {
        if (!ps2_game_overrides::detail::lcsPlayerInVehicle(rdram))
            return 0u;
        auto read32 = [rdram](uint32_t address)
        {
            uint32_t value = 0u;
            std::memcpy(&value, rdram + address, sizeof(value));
            return value;
        };
        const uint32_t ped = read32(0x00408E40u + rdram[0x003D9BC8u] * 0x190u);
        return read32(ped + 0x534u);
    }

    // As in Vice City: the game's list (0x16A298).
    bool lcsVehicleHasRadio(const uint8_t *rdram, uint32_t vehicle)
    {
        int16_t model = 0;
        std::memcpy(&model, rdram + vehicle + 0x58u, 2);
        for (const int16_t without : {-982, 138, 147, 148, 157, 158, 196})
            if (model == without)
                return false;
        return true;
    }

    uint32_t lcsRadioOffNameAddr(uint8_t *rdram)
    {
        // The GXT loads late, so look at most every 60 frames until found, and
        // re-check the cached spot (a reload can move it).
        static uint32_t s_addr = 0;
        static int s_cooldown = 0;
        const char needle[] = "Radio Off";
        uint8_t pat[(sizeof(needle) - 1) * 2] = {};
        for (size_t i = 0; i + 1 < sizeof(needle); ++i)
            pat[i * 2] = static_cast<uint8_t>(needle[i]);
        static const uint8_t kCustomPat[] = {'C', 0, 'u', 0, 's', 0, 't', 0, 'o', 0, 'm', 0, 0, 0};
        if (s_addr != 0u && (std::memcmp(rdram + s_addr, pat, sizeof(pat)) == 0 ||
                             std::memcmp(rdram + s_addr, kCustomPat, sizeof(kCustomPat)) == 0))
            return s_addr;
        s_addr = 0u;
        if (s_cooldown-- > 0)
            return 0u;
        s_cooldown = 60;
        for (uint32_t a = 0x00100000u; a + sizeof(pat) + 2u < PS2_GUEST_RAM_SIZE; a += 2u)
            if (std::memcmp(rdram + a, pat, sizeof(pat)) == 0 && rdram[a + sizeof(pat)] == 0u)
            {
                s_addr = a;
                if (std::getenv("PS2X_RADIO_TRACE") != nullptr)
                    std::cerr << "[radio] \"Radio Off\" text at 0x" << std::hex << a << std::dec << std::endl;
                break;
            }
        return s_addr;
    }

    // ---- Weapon wheel (LCS) ------------------------------------------------
    // The player's weapon slots: 10 at ped +0x594, 0x1C each (type +0, clip
    // +8, total +0xC), the current slot the byte at +0x6B8. Choosing a slot
    // writes the player's selected slot, +0xB64: the byte the game's weapon
    // switch (0x34BE08) writes as VCS's (0x237048) writes +0xCC8.
    constexpr uint32_t kLcsPedWeapons = 0x594u, kLcsPedCurrentSlot = 0x6B8u, kLcsPedSelectedSlot = 0xB64u;

    const char *lcsWeaponName(int type)
    {
        // The game's weapon types (CWeaponInfo order, Unarmed..Camera).
        static const char *const kNames[] = {
            "Fist", "Brass Knuckles", "Screwdriver", "Golf Club", "Nightstick", "Knife", "Baseball Bat", "Hammer",
            "Meat Cleaver", "Machete", "Katana", "Chainsaw", "Grenades", "Remote Grenades", "Tear Gas", "Molotovs",
            "Rocket", "Pistol", "Magnum", "Shotgun", "Combat Shotgun", "Stubby Shotgun", "Tec-9", "Micro SMG",
            "Silenced Ingram", "MP5", "M4", "AK-47", "Sniper Rifle", "Laser Scope Sniper", "Rocket Launcher",
            "Flamethrower", "M60", "Minigun", "Detonator", "Heli Cannon", "Camera"};
        return (type >= 0 && type < static_cast<int>(sizeof(kNames) / sizeof(kNames[0]))) ? kNames[type] : "";
    }

    bool lcsWeaponShowsAmmo(int type)
    {
        return type >= 12 && type != 34 && type != 36;
    }

    bool lcsWeaponSlots(Ps2WeaponSlot *slots, int &current)
    {
        const uint8_t *rdram = g_lcsRdram.load(std::memory_order_acquire);
        if (rdram == nullptr)
            return false;
        const uint32_t ped = lcsPlayerPed(rdram);
        if (ped == 0u || ped + 0xC00u > PS2_RAM_SIZE)
            return false;
        auto read32 = [rdram](uint32_t a)
        {
            int32_t v = 0;
            std::memcpy(&v, rdram + a, 4);
            return v;
        };
        for (int k = 0; k < kWeaponWheelSlots; ++k)
        {
            const uint32_t at = ped + kLcsPedWeapons + static_cast<uint32_t>(k) * 0x1Cu;
            const int type = read32(at);
            slots[k].type = (type > 0 && type < 64) || k == 0 ? std::max(0, type) : -1;
            slots[k].clip = read32(at + 8u);
            slots[k].total = read32(at + 0xCu);
        }
        current = static_cast<int8_t>(rdram[ped + kLcsPedCurrentSlot]);
        return true;
    }

    // The HUD icon of each weapon type in GTA3PS2.IMG ("" where none).
    const char *const kLcsWeaponIcons[] = {
        "fist", "brassknuckle", "screwdriver", "golfclub", "nitestick", "knifecur", "bat", "handaxe", "cleaver",
        "machete", "katana", "chnsaw", "grenade", "", "teargas", "molotov", "", "colt45", "python", "chromegun",
        "shotgspa", "buddyshot", "tec9", "uzi", "ingramsl", "mp5lng", "m4", "ruger", "sniper", "laser", "rocketla",
        "flame", "m60", "minigun", "bomb", "", "camera"};

    // Window thread side runs off g_lcsRdram; game thread, once a frame:
    // apply a choice; PS2X_WEAPON_SLOT_TEST=<vsync>:<slot> selects a slot the
    // same way (research), logging the slots.
    void lcsWeaponWheelFrame(uint8_t *rdram, PS2Runtime *runtime)
    {
        g_lcsRdram.store(rdram, std::memory_order_release);
        if (static const char *s_slotTest = std::getenv("PS2X_WEAPON_SLOT_TEST"); s_slotTest != nullptr && runtime != nullptr)
        {
            static bool s_done = false;
            static uint64_t s_logAt = 0;
            const uint64_t tick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
            const uint32_t ped = lcsPlayerPed(rdram);
            if (ped != 0u && tick >= std::strtoull(s_slotTest, nullptr, 10) && (!s_done || tick >= s_logAt))
            {
                std::ostringstream line;
                line << "[weapon] lcs current " << int(rdram[ped + kLcsPedCurrentSlot]) << " selected "
                     << int(rdram[ped + kLcsPedSelectedSlot]) << " slots";
                for (int k = 0; k < 10; ++k)
                {
                    const uint32_t at = ped + kLcsPedWeapons + k * 0x1Cu;
                    line << " " << vcsRead32(rdram, at) << "/" << vcsRead32(rdram, at + 8u) << "/" << vcsRead32(rdram, at + 0xCu);
                }
                std::cerr << line.str() << std::endl;
                s_logAt = tick + 60u;
                if (!s_done)
                {
                    // "<vsync>:<slot>[,<vsync>:<slot>...]": the next pair waits for its vsync.
                    static const char *s_at = s_slotTest;
                    const char *colon = std::strchr(s_at, ':');
                    rdram[ped + kLcsPedSelectedSlot] = static_cast<uint8_t>(colon ? std::atoi(colon + 1) : 0);
                    std::cerr << "[weapon] lcs select slot " << (colon ? std::atoi(colon + 1) : 0) << std::endl;
                    const char *comma = std::strchr(s_at, ',');
                    if (comma == nullptr)
                        s_done = true;
                    else
                        s_at = comma + 1;
                    s_slotTest = s_at; // the next pair's vsync gates the outer check
                }
            }
        }
        if (const int slot = ps2WeaponWheelTakeChoice(); slot >= 0 && slot < kWeaponWheelSlots)
            if (const uint32_t ped = lcsPlayerPed(rdram); ped != 0u && ped + 0xC00u <= PS2_RAM_SIZE)
                rdram[ped + kLcsPedSelectedSlot] = static_cast<uint8_t>(slot);
    }

    // ---- Autosave (LCS) ------------------------------------------------------
    // The pause menu's save (0x339200 at 0x3396E0..0x339700) is: prepare
    // 0x2D0FE8(storage, 0), the flag 0x3D505C = 1, then save 0x2D1D18(storage,
    // slot) with the storage object 0x60D780 and a 0-based slot. The card file
    // is "<slot+1>: <last mission>" in BASLUS-21423GTA30001, and the Load Game
    // menu lists file names: the autosave is renamed "1: Autosave" (owner:
    // slot 1, as the Definitive Editions).
    constexpr uint32_t kLcsSaveStorage = 0x0060D780u;
    std::atomic<bool> g_lcsAutosaveRequest{false};
    bool g_lcsAutosaveRenamePending = false;
    bool g_lcsAutosaveTailCall = false;
    uint32_t g_lcsSavePointAt = 0;
    uint32_t g_lcsClockWas[2] = {0u, 0u};
    bool g_lcsClockSaved = false;
    uint8_t g_lcsSavePointWas[12] = {};
    // Slot 1 is the autosave's (owner): the save menu may not write it. The
    // card refuses a write to a "1: ..." file unless the autosave is saving
    // (the game then reports the save as failed).
    std::atomic<bool> g_lcsAutosaveSaving{false};
    // The safehouse for the autosave (autosave_safehouse.txt: x y z area):
    // the game's save point and current interior area at a real safehouse
    // moment - a manual save at a bed, or loading a save other than the
    // autosave. (Not "inside near the save point": an old autosave's load
    // leaves interior state outdoors and would teach it the wrong spot.)
    void lcsRememberSafehouse(const uint8_t *rdram, const char *why)
    {
        const uint32_t area = vcsRead32(rdram, 0x003DA048u);
        const uint32_t space = vcsRead32(rdram, 0x003CF0F4u);
        if (area == 0u || area >= 32u || space < 0x00100000u || space + 0x30u > PS2_RAM_SIZE)
            return;
        float sp[3];
        std::memcpy(sp, rdram + space + 0x1Cu, 12);
        std::ofstream out(ps2ConfigDirectory() / "autosave_safehouse.txt", std::ios::trunc);
        out << sp[0] << " " << sp[1] << " " << sp[2] << " " << area << "\n";
        std::cerr << "[autosave] safehouse (" << why << ") " << sp[0] << ", " << sp[1] << ", " << sp[2] << " area " << area
                  << std::endl;
    }

    // A manual save happened (the mission retry forgets its marker: the save
    // icon's script holds the on-mission flag while its menu is up).
    std::atomic<bool> g_lcsManualSaveSeen{false};
    bool lcsCardWriteGuard(const std::string &guestPath)
    {
        if (!g_lcsAutosaveSaving.load())
        {
            g_lcsManualSaveSeen.store(true);
            if (const uint8_t *rd = g_lcsRdram.load(std::memory_order_acquire); rd != nullptr)
                lcsRememberSafehouse(rd, "manual save");
        }
        const size_t slash = guestPath.find_last_of('/');
        const std::string name = slash == std::string::npos ? guestPath : guestPath.substr(slash + 1);
        // With autosave off, slot 1 is an ordinary slot again (the base game);
        // turning it back on moves a save made there meanwhile to a free slot
        // before the next autosave (lcsProtectSlot1).
        if (name.rfind("1: ", 0) != 0 || g_lcsAutosaveSaving.load() || !ps2HostSettings().autosave)
            return true;
        std::cerr << "[autosave] refused a save to slot 1 (\"" << name << "\"): it is the autosave slot" << std::endl;
        ps2ShowNotice("AUTOSAVE SLOT", "Slot 1 is for autosaves only. Please save to slots 2-8.");
        return false;
    }

    // Whether the autosave was made outdoors, and where: kept next to the saves
    // (<card>/.lcs-autosave: 0 or 1, x y z), so that it goes along when they are
    // copied to another PC. It used to be autosave_outside.txt in the settings
    // folder, which a copied save left behind: it loaded without the radar and
    // in the interior's lighting (owner's second PC, 2026-12-24).
    std::filesystem::path lcsAutosaveNote() { return PS2Runtime::getIoPaths().mcRoot / ".lcs-autosave"; }
    void lcsNoteAutosave(bool outside, const float *at)
    {
        std::ofstream out(lcsAutosaveNote(), std::ios::trunc);
        out << (outside ? 1 : 0) << " " << at[0] << " " << at[1] << " " << at[2] << "\n";
        out.close();
        std::error_code ec;
        if (out)
            std::filesystem::remove(ps2ConfigDirectory() / "autosave_outside.txt", ec);
    }

    // The end of the frame hook: when an autosave is due, continue into the
    // game's save 0x2D1D18(storage, slot 0) with this hook's own return
    // address, as if the game called it there; it returns to the game.
    void lcsAutosaveTail(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_lcsAutosaveTailCall)
            return;
        g_lcsAutosaveTailCall = false;
        static PS2Runtime::RecompiledFunction s_save = runtime->lookupFunction(0x002D1D18u);
        if (!s_save)
            return;
        SET_GPR_U32(ctx, 4, kLcsSaveStorage);
        SET_GPR_U32(ctx, 5, 0u);
        g_lcsAutosaveSaving.store(true); // cleared once the file is renamed
        // The game's clock (hour 0x3D9B74, minute 0x3D9B80): the save moves it
        // on six hours, as sleeping at a bed does (owner run 2026-12-01: the
        // time-of-day lighting jumped to evening). Put back once saved, as the
        // GTA III autosave mod does with that game's clock.
        g_lcsClockWas[0] = vcsRead32(rdram, 0x003D9B74u);
        g_lcsClockWas[1] = vcsRead32(rdram, 0x003D9B80u);
        g_lcsClockSaved = true;
        {
            // And the file: the save adds the six hours before it writes, so it
            // starts six hours back and records the real time.
            const uint32_t back = (g_lcsClockWas[0] + 18u) % 24u;
            std::memcpy(rdram + 0x003D9B74u, &back, 4);
        }
        // Whether the player is outside (the HUD's "inside an interior" flag,
        // $gp+0x2F18 = 0x3D9E08, which hides the radar): a load sets it, and
        // only walking out of an interior clears it - so a load of an autosave
        // made outside clears it (lcsAutosaveLoaded) or the radar stays off.
        if (const uint32_t ped = lcsPlayerPed(rdram); ped != 0u)
        {
            float at[3];
            std::memcpy(at, rdram + ped + 0x30u, 12);
            lcsNoteAutosave(vcsRead32(rdram, 0x003D9E08u) == 0u, at);
        }
        // Saved as if at the safehouse (owner idea, 2026-12-01): when the
        // safehouse's interior is known (remembered while the player was in
        // it, autosave_safehouse.txt: x y z area), the file keeps the game's
        // save point there and records that interior as the current area
        // (0x3DA048) and the inside flag, as a save made at the bed does - so
        // the load sets up the interior like a normal save. Loading outdoors
        // instead left interior state behind (dark lighting, missing outdoor
        // textures). The area and flag are put back at once: the save data is
        // built during the call. Unknown interior: the older behaviour below.
        {
            std::ifstream in(ps2ConfigDirectory() / "autosave_safehouse.txt");
            float h[3] = {0.0f, 0.0f, 0.0f};
            uint32_t area = 0u;
            const uint32_t space = vcsRead32(rdram, 0x003CF0F4u);
            // Research only (PS2X_AUTOSAVE_SAFEHOUSE=1): in a scripted test the
            // load put the player in the right room with the right area, but
            // the interior stayed dark and unfurnished, so other world state
            // in the save still says outdoors.
            if (std::getenv("PS2X_AUTOSAVE_SAFEHOUSE") != nullptr && (in >> h[0] >> h[1] >> h[2] >> area) && area != 0u && area < 32u && space >= 0x00100000u &&
                space + 0x30u <= PS2_RAM_SIZE)
            {
                lcsNoteAutosave(false, h);
                std::memcpy(g_lcsSavePointWas, rdram + space + 0x1Cu, 12);
                g_lcsSavePointAt = space + 0x1Cu;
                std::memcpy(rdram + g_lcsSavePointAt, h, 12);
                const uint32_t areaWas = vcsRead32(rdram, 0x003DA048u), insideWas = vcsRead32(rdram, 0x003D9E08u);
                const uint32_t one = 1u;
                std::memcpy(rdram + 0x003DA048u, &area, 4);
                std::memcpy(rdram + 0x003D9E08u, &one, 4);
                std::cerr << "[autosave] saved as at the safehouse " << h[0] << ", " << h[1] << ", " << h[2] << " area "
                          << area << std::endl;
                const uint32_t ped = lcsPlayerPed(rdram);
                float pedWas[3] = {0.0f, 0.0f, 0.0f};
                if (ped != 0u)
                {
                    std::memcpy(pedWas, rdram + ped + 0x30u, 12);
                    std::memcpy(rdram + ped + 0x30u, h, 12); // the player too, as at the bed
                }
                s_save(rdram, ctx, runtime);
                if (ped != 0u)
                    std::memcpy(rdram + ped + 0x30u, pedWas, 12);
                std::memcpy(rdram + 0x003DA048u, &areaWas, 4);
                std::memcpy(rdram + 0x003D9E08u, &insideWas, 4);
                return;
            }
        }
        // Where the load puts the player: the mission script's save-point
        // variable (script space +0x1C, x y z; the safehouse a normal save is
        // made at). An autosave is made anywhere, so it points at the player
        // for the save and is put back once the file is written.
        const uint32_t space = vcsRead32(rdram, 0x003CF0F4u);
        const uint32_t ped = lcsPlayerPed(rdram);
        if (space >= 0x00100000u && space + 0x30u <= PS2_RAM_SIZE && ped != 0u)
        {
            std::memcpy(g_lcsSavePointWas, rdram + space + 0x1Cu, 12);
            g_lcsSavePointAt = space + 0x1Cu;
            std::memcpy(rdram + g_lcsSavePointAt, rdram + ped + 0x30u, 12);
            float p[3];
            std::memcpy(p, rdram + g_lcsSavePointAt, 12);
            std::cerr << "[autosave] save point -> " << p[0] << ", " << p[1] << ", " << p[2] << std::endl;
        }
        s_save(rdram, ctx, runtime);
    }


    // ---- Autosave load: leave the safehouse through its own door ----------
    // A save loads with the player in the safehouse interior (area 0x3DA048
    // set, the script's interior set-up done); walking out of the door runs
    // the script's exit, which undoes all of it. An autosave made outdoors
    // loads outside, so the exit never ran: dark lighting, outdoor textures
    // and rain broken further away (owner drives 2026-12-01; resetting the
    // area and the inside flag by hand was not enough). So the player is put
    // on the interior's exit trigger, the game's exit runs (area -> 0, player
    // outside the door), and the player is then put back where the autosave
    // was made. Exit triggers: the last interior position before an area
    // n -> 0 change, learned whenever the player walks out
    // (autosave_doors.txt: area x y z); Saint Mark's (area 1) measured.
    struct LcsDoor { uint32_t area; float at[3]; };
    std::vector<LcsDoor> &lcsDoors()
    {
        static std::vector<LcsDoor> s_doors;
        static bool s_loaded = false;
        if (!s_loaded)
        {
            s_loaded = true;
            s_doors.push_back(LcsDoor{1u, {1146.9f, -247.0f, 23.1f}}); // Saint Mark's (owner drive)
            std::ifstream in(ps2ConfigDirectory() / "autosave_doors.txt");
            LcsDoor d{};
            while (in >> d.area >> d.at[0] >> d.at[1] >> d.at[2])
            {
                bool found = false;
                for (LcsDoor &e : s_doors)
                    if (e.area == d.area)
                    {
                        e = d;
                        found = true;
                    }
                if (!found)
                    s_doors.push_back(d);
            }
        }
        return s_doors;
    }
    // Whether the autosave just loaded, with the player at `at`, was made
    // outdoors. By its note if that is this save's; by the old note; else by the
    // place: outdoors unless it is in a safehouse (bed to door is 9 units).
    bool lcsAutosaveWasOutside(const float *at)
    {
        const auto within = [at](const float *spot, float reach)
        { return std::hypot(at[0] - spot[0], at[1] - spot[1]) < reach && std::fabs(at[2] - spot[2]) < 5.0f; };
        int outside = 0;
        float where[3] = {0.0f, 0.0f, 0.0f};
        if (std::ifstream in(lcsAutosaveNote()); in >> outside >> where[0] >> where[1] >> where[2] && within(where, 5.0f))
            return outside == 1;
        if (std::ifstream in(ps2ConfigDirectory() / "autosave_outside.txt"); in >> outside)
            return outside == 1;
        bool safehouse = false;
        for (const LcsDoor &d : lcsDoors())
            safehouse = safehouse || within(d.at, 12.0f);
        uint32_t area = 0u;
        if (std::ifstream in(ps2ConfigDirectory() / "autosave_safehouse.txt"); in >> where[0] >> where[1] >> where[2] >> area)
            safehouse = safehouse || within(where, 12.0f);
        std::cerr << "[autosave] no note for this save: made " << (safehouse ? "in the safehouse" : "outdoors") << ", by its place"
                  << std::endl;
        return !safehouse;
    }
    int g_lcsDoorExitState = 0; // 0 none, 1 waiting for the exit, 2 settling outside, 3 back, settling
    float g_lcsDoorTarget[3] = {0.0f, 0.0f, 0.0f};
    uint32_t g_lcsDoorFrames = 0;
    bool lcsStartDoorExit(uint8_t *rdram)
    {
        const uint32_t area = vcsRead32(rdram, 0x003DA048u);
        const uint32_t ped = lcsPlayerPed(rdram);
        if (area == 0u || ped == 0u)
            return false;
        for (const LcsDoor &d : lcsDoors())
            if (d.area == area)
            {
                std::memcpy(g_lcsDoorTarget, rdram + ped + 0x30u, 12);
                std::memcpy(rdram + ped + 0x30u, d.at, 12);
                g_lcsDoorExitState = 1;
                g_lcsDoorFrames = 0;
                ps2CurtainSet(true); // the trip through the door is not shown,
                ps2AudioSetTransitionMute(true); // nor heard (traffic, the landing grunt)
                std::cerr << "[autosave] leaving the safehouse (area " << area << ") through its door, then back to "
                          << g_lcsDoorTarget[0] << ", " << g_lcsDoorTarget[1] << ", " << g_lcsDoorTarget[2] << std::endl;
                return true;
            }
        std::cerr << "[autosave] no door known for area " << area << ": resetting the area by hand" << std::endl;
        return false;
    }
    void lcsDoorExitFrame(uint8_t *rdram)
    {
        const uint32_t area = vcsRead32(rdram, 0x003DA048u);
        const uint32_t ped = lcsPlayerPed(rdram);
        // Learn doors: the last interior position before the area goes to 0
        // on its own (not during the sequence below).
        static uint32_t s_lastArea = 0;
        static float s_lastInside[3] = {0.0f, 0.0f, 0.0f};
        if (ped != 0u && g_lcsDoorExitState == 0)
        {
            if (area != 0u)
                std::memcpy(s_lastInside, rdram + ped + 0x30u, 12);
            else if (s_lastArea != 0u && s_lastArea < 32u)
            {
                bool known = false;
                for (LcsDoor &d : lcsDoors())
                    if (d.area == s_lastArea)
                        known = true;
                if (!known)
                {
                    lcsDoors().push_back(LcsDoor{s_lastArea, {s_lastInside[0], s_lastInside[1], s_lastInside[2]}});
                    std::ofstream out(ps2ConfigDirectory() / "autosave_doors.txt", std::ios::app);
                    out << s_lastArea << " " << s_lastInside[0] << " " << s_lastInside[1] << " " << s_lastInside[2] << "\n";
                    std::cerr << "[autosave] learned the door of area " << s_lastArea << ": " << s_lastInside[0] << ", "
                              << s_lastInside[1] << ", " << s_lastInside[2] << std::endl;
                }
            }
        }
        s_lastArea = area;
        // While the door exit runs behind the curtain, the game runs at 3x
        // (game speed 0x3D9CE4, as the wheels set it) - its fade and move take
        // a third of the time; put back for the settle afterwards.
        {
            static bool s_fast = false;
            static float s_speed = 1.0f;
            const bool want = g_lcsDoorExitState == 1;
            if (want && !s_fast)
            {
                std::memcpy(&s_speed, rdram + 0x003D9CE4u, 4);
                if (!std::isfinite(s_speed) || s_speed <= 0.0f || s_speed > 4.0f)
                    s_speed = 1.0f;
                s_fast = true;
            }
            if (want)
            {
                const float fast = 3.0f;
                std::memcpy(rdram + 0x003D9CE4u, &fast, 4);
            }
            else if (s_fast)
            {
                std::memcpy(rdram + 0x003D9CE4u, &s_speed, 4);
                s_fast = false;
            }
        }
        if (g_lcsDoorExitState == 0 || ped == 0u)
            return;
        ++g_lcsDoorFrames;
        if (g_lcsDoorExitState == 1 && area == 0u)
        {
            g_lcsDoorExitState = 2; // out: let the exit finish (its fade, the move outside)
            g_lcsDoorFrames = 0;
        }
        else if (g_lcsDoorExitState == 1 && g_lcsDoorFrames > 600u)
        {
            // No exit in 10 s: the old way, by hand.
            const uint32_t zero = 0u;
            std::memcpy(rdram + 0x003D9E08u, &zero, 4);
            std::memcpy(rdram + 0x003DA048u, &zero, 4);
            std::memcpy(rdram + ped + 0x30u, g_lcsDoorTarget, 12);
            g_lcsDoorExitState = 0;
            std::cerr << "[autosave] the door did not open: area reset by hand" << std::endl;
            ps2CurtainSet(false);
            ps2AudioSetTransitionMute(false);
        }
        else if (g_lcsDoorExitState == 2 && g_lcsDoorFrames > 30u)
        {
            std::memcpy(rdram + ped + 0x30u, g_lcsDoorTarget, 12);
            g_lcsDoorExitState = 3;
            g_lcsDoorFrames = 0;
            std::cerr << "[autosave] out of the safehouse; back where the autosave was made" << std::endl;
        }
        else if (g_lcsDoorExitState == 3 && g_lcsDoorFrames > 30u)
        {
            g_lcsDoorExitState = 0; // a second for the camera and the streets to settle, then the fade in
            ps2CurtainSet(false);
            ps2AudioSetTransitionMute(false);
        }
    }

    bool lcsRenameAutosaveFile()
    {
        const std::filesystem::path dir = PS2Runtime::getIoPaths().mcRoot / "BASLUS-21423GTA30001";
        std::error_code ec;
        std::filesystem::path written;
        for (const auto &e : std::filesystem::directory_iterator(dir, ec))
        {
            const std::string name = ps2_stubs::memoryCardName(e.path());
            if (name.rfind("1: ", 0) == 0 && name != "1: Autosave")
                written = e.path();
        }
        if (written.empty())
            return false;
        const std::filesystem::path autosave = ps2_stubs::memoryCardHostPath(dir, "1: Autosave");
        std::filesystem::remove(autosave, ec);
        std::filesystem::rename(written, autosave, ec);
        std::cerr << "[autosave] saved to slot 1 (" << ps2_stubs::memoryCardName(written) << " -> 1: Autosave)"
                  << (ec ? " rename failed" : "") << std::endl;
        return !ec;
    }

    // Before the first autosave: a player's own save already in slot 1 (any
    // name but "Autosave") is kept - copied to config/save_backups, then moved
    // to the first free slot 2..8 (the menu lists a slot by its file name, so
    // it shows and loads there); with no free slot it stays only in the backup.
    void lcsProtectSlot1()
    {
        const std::filesystem::path dir = PS2Runtime::getIoPaths().mcRoot / "BASLUS-21423GTA30001";
        std::error_code ec;
        std::filesystem::path mine;
        bool used[10] = {};
        for (const auto &e : std::filesystem::directory_iterator(dir, ec))
        {
            const std::string name = ps2_stubs::memoryCardName(e.path());
            if (name.size() > 3 && name[1] == ':' && name[2] == ' ' && name[0] >= '1' && name[0] <= '8')
            {
                used[name[0] - '0'] = true;
                if (name[0] == '1' && name != "1: Autosave")
                    mine = e.path();
            }
        }
        if (mine.empty())
            return;
        const std::filesystem::path backups = ps2ConfigDirectory() / "save_backups";
        std::filesystem::create_directories(backups, ec);
        std::filesystem::copy_file(mine, backups / mine.filename(), std::filesystem::copy_options::overwrite_existing, ec);
        const std::string title = ps2_stubs::memoryCardName(mine).substr(3);
        for (int slot = 2; slot <= 8; ++slot)
            if (!used[slot])
            {
                const std::filesystem::path to = dir / ps2_stubs::memoryCardHostName(std::to_string(slot) + ": " + title);
                std::filesystem::rename(mine, to, ec);
                std::cerr << "[autosave] your slot 1 save \"" << title << "\" moved to slot " << slot
                          << (ec ? " (failed)" : "") << "; a copy is in " << backups.string() << std::endl;
                return;
            }
        std::cerr << "[autosave] slot 1 \"" << title << "\": no free slot to move it to; kept in " << backups.string()
                  << std::endl;
    }

    // The retry screen's pause (lcsAutosaveFrame): the speed it replaced, put
    // back from the window thread when the choice is made.
    std::atomic<bool> g_lcsRetryFrozen{false};
    uint32_t g_retryUserPause = 0x003D9CB4u; // the game's, set when frozen
    void lcsRetryUnfreeze(int)
    {
        if (!g_lcsRetryFrozen.exchange(false))
            return;
        if (uint8_t *rdram = g_lcsRdram.load(std::memory_order_acquire); rdram != nullptr)
            rdram[g_retryUserPause] = 0u; // CTimer::EndUserPause (LCS 0x2B50C8)
    }

    // The stock model request may call into texture and animation streaming
    // before it links the weapon model into the queue.
    std::vector<uint32_t> g_lcsRetryModelRequests;
    uint32_t g_lcsRetryRequestTail = 0;
    uint32_t g_lcsRetryLoadTail = 0;

    struct RetryWeapons
    {
        uint32_t slots, equipped, typeLimit;
        uint32_t infoFn, requestFn, grantFn, equipFn;
        uint32_t modelReadyFn, modelTablePtr, requestSource, loadRequestedFn;
    };

    struct RetryWeaponSlot
    {
        uint32_t type, clip, total;
    };

    struct RetryInventory
    {
        std::array<RetryWeaponSlot, 10> slots{};
        uint8_t equipped = 0;
    };

    bool retryWeaponModelsReady(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const RetryWeapons &game,
                                const RetryInventory &inventory, bool request = true)
    {
        const uint32_t sp = (getRegU32(ctx, 29) - 0x400u) & ~0xFu;
        bool ready = true;
        for (const auto &slot : inventory.slots)
        {
            if (slot.type == 0u || slot.type >= game.typeLimit)
                continue;
            const uint32_t info = lcsCallGuest(rdram, ctx, runtime, game.infoFn, sp, {slot.type});
            if (info < 0x00100000u || info > PS2_RAM_SIZE - 0x68u)
                return false;
            for (uint32_t offset : {0x60u, 0x64u})
            {
                const uint32_t model = vcsRead32(rdram, info + offset);
                if (model == UINT32_MAX)
                    continue;
                if (game.modelReadyFn != 0u)
                {
                    if (lcsCallGuest(rdram, ctx, runtime, game.modelReadyFn, sp, {model}) != 0u)
                        continue;
                    lcsCallGuest(rdram, ctx, runtime, game.requestFn, sp, {model, 4u, game.requestSource});
                }
                else
                {
                    const uint64_t state = uint64_t(vcsRead32(rdram, game.modelTablePtr)) + uint64_t(model) * 0x14u + 0xCu;
                    if (state >= PS2_RAM_SIZE)
                        return false;
                    if (rdram[state] == 1u)
                        continue;
                    if (request)
                        g_lcsRetryModelRequests.push_back(model);
                }
                ready = false;
            }
        }
        return ready;
    }

    void retryRestoreWeapons(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const RetryWeapons &game,
                             const RetryInventory &inventory, uint32_t ped)
    {
        const uint32_t sp = (getRegU32(ctx, 29) - 0x400u) & ~0xFu;
        const uint32_t equipped = inventory.equipped < inventory.slots.size() ? inventory.equipped : 0u;
        for (uint32_t i = 0; i < inventory.slots.size(); ++i)
        {
            const auto &slot = inventory.slots[i];
            if (slot.type == 0u || slot.type >= game.typeLimit)
                continue;
            const uint32_t address = ped + game.slots + i * 0x1Cu;
            if (vcsRead32(rdram, address) != slot.type)
                lcsCallGuest(rdram, ctx, runtime, game.grantFn, sp, {ped, slot.type, slot.total, 1u});
            if (vcsRead32(rdram, address) == slot.type)
            {
                std::memcpy(rdram + address + 8u, &slot.clip, sizeof(slot.clip));
                std::memcpy(rdram + address + 0xCu, &slot.total, sizeof(slot.total));
            }
        }
        lcsCallGuest(rdram, ctx, runtime, game.equipFn, sp, {ped, equipped});
    }

    // What the game's scripts say on the screen when a mission ends: their
    // text's key, seen in CText::Get (VCS 0x3FB1A8, LCS 0x332E68). Side jobs
    // (VCS: Phil's shooting range) never register as passed.
    bool g_retryPassText = false, g_retryFailText = false;
    PS2Runtime::RecompiledFunction g_retryTextGet = nullptr;
    void retryTextGet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t at = getRegU32(ctx, 5);
        if (at >= 0x00100000u && at + 8u <= PS2_RAM_SIZE)
        {
            const char *const text = reinterpret_cast<const char *>(rdram + at);
            const std::string_view key(text, strnlen(text, 8));
            if (key == "M_PASS" || key == "M_PASSN" || key == "EM_PASS" || key == "RAMP_P" || key == "SRNG_W")
                g_retryPassText = true;
            else if (key == "M_FAIL" || key == "EM_FAIL" || key == "RAMP_F" || key == "SRNG_E0")
                g_retryFailText = true;
        }
        g_retryTextGet(rdram, ctx, runtime);
    }
    void retryWatchTexts(PS2Runtime &runtime, uint32_t textGet)
    {
        if ((g_retryTextGet = runtime.lookupFunction(textGet)))
            runtime.replaceFunction(textGet, &retryTextGet);
    }

    // Mission retry, shared by the games: their addresses (RetryGame).
    uint64_t g_vcsRetrySaveMenuTick = 0;
    unsigned g_vcsRetryPassSerial = 0;

    struct RetryGame
    {
        uint32_t scriptSpacePtr;    // the pointer to the script variables
        uint32_t missionFlagOffset; // the word holding the "on a mission" variable's offset
        uint32_t passKey;           // the last passed mission's name key (8 chars)
        uint32_t playerInfo, playerIndex; // CWorld::Players (0x190 each), the index byte
        uint32_t playerStateOffset; // 0 = playing, 1 = wasted, 2 = busted
        uint32_t userPause;         // the timer's user pause (the pause menu's)
        uint32_t soundFn, soundObj; // front-end sound: soundFn(soundObj, id, 0)
        uint32_t soundIds[4];       // 0, move, confirm, cancel
        std::vector<uint32_t> cutsceneFlags; // bytes set during cutscenes
        uint32_t (*playerPed)(const uint8_t *);
        uint32_t (*playerVehicle)(const uint8_t *);
        bool (*controlsEnabled)(const uint8_t *);
        RetryWeapons weapons;
        uint32_t inVehicleFn; // optional native ped state check
    };
    void missionRetryFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const RetryGame &g)
    {
        // Mission retry (owner request; GTA III autosave mod / Definitive
        // Edition idea). "On a mission": the script variable whose offset the
        // game keeps at 0x3D9C10 (script space *0x3CF0F4). Where the player
        // stood when it turned on is the mission's start marker. When it turns
        // off without a pass (the passed-mission key 0x3D9F18 unchanged), a
        // prompt offers to put the player back on that marker - the game then
        // starts the mission itself, cutscene and all. Shown a few seconds
        // later, and again after a respawn (wasted / busted), so a respawn
        // does not undo the move.
        if (ps2HostSettings().missionRetry)
        {
            static uint32_t s_wasOn = 0;
            static float s_marker[3] = {0.0f, 0.0f, 0.0f};
            static bool s_haveMarker = false;
            static std::string s_keyAtStart;
            static uint64_t s_promptAt = 0, s_promptUntil = 0;
            static uint32_t s_promptPed = 0;
            static RetryInventory s_inventory;
            static bool s_lostInventory = false;
            static uint64_t s_weaponDeadline = 0;
            static bool s_shortMission = false;
            const uint64_t tick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
            const uint32_t space = vcsRead32(rdram, g.scriptSpacePtr);
            const uint32_t flagAt = vcsRead32(rdram, g.missionFlagOffset);
            const uint32_t ped = g.playerPed(rdram);
            const uint32_t info = g.playerInfo + uint32_t(rdram[g.playerIndex]) * 0x190u;
            const uint8_t playerState = rdram[info + g.playerStateOffset];
            const auto currentVehicle = [&]() -> uint32_t
            {
                if (g.inVehicleFn == 0u)
                    return g.playerVehicle(rdram);
                if (ped == 0u)
                    return 0;
                const uint32_t vehicle = g.playerVehicle(rdram);
                if (vehicle == 0u)
                    return 0;
                const uint32_t sp = (getRegU32(ctx, 29) - 0x400u) & ~0xFu;
                return lcsCallGuest(rdram, ctx, runtime, g.inVehicleFn, sp, {ped}) ? vehicle : 0u;
            };
            const std::string key(reinterpret_cast<const char *>(rdram + g.passKey),
                                  strnlen(reinterpret_cast<const char *>(rdram + g.passKey), 8));
            uint32_t on = 0u;
            if (space >= 0x00100000u && flagAt != 0u && flagAt < 0x20000u && space + flagAt + 4u <= PS2_RAM_SIZE)
                on = vcsRead32(rdram, space + flagAt);
            // Not a mission: the flag set briefly by the game itself around a
            // load (VCS sets it while the player wakes in the safehouse - the
            // screen came up on the first steps after loading, owner run). A
            // start within 10 s of a new player (load), or a "mission" that
            // ends within 5 s, is not offered.
            static uint32_t s_seenPed = 0;
            static uint64_t s_pedSince = 0, s_startedAt = 0;
            if (ped != s_seenPed)
            {
                s_seenPed = ped;
                s_pedSince = tick;
            }
            static unsigned s_lastPassSerial = 0;
            const bool vcs = g.playerPed == &vcsPlayerPed;
            const bool passed = (vcs && s_lastPassSerial != g_vcsRetryPassSerial) || std::exchange(g_retryPassText, false);
            if (vcs)
                s_lastPassSerial = g_vcsRetryPassSerial;
            // LCS: the safehouse save icon's script sets the on-mission flag
            // and clears it after its menu (owner repro 2026-12-05: retry
            // offered after a save). Its screens (frontend screen word
            // 0x634B98: Save Game? 42, slot list 44, Save? 45) or a manual
            // save write mean it was the save menu.
            const uint32_t lcsScreen = vcs ? 0u : vcsRead32(rdram, 0x00634B98u);
            const bool lcsSaveMenu = !vcs && ((rdram[g.userPause] != 0u &&
                                               (lcsScreen == 42u || lcsScreen == 44u || lcsScreen == 45u)) ||
                                              g_lcsManualSaveSeen.exchange(false));
            const bool saveMenu = lcsSaveMenu || (vcs && g_vcsRetrySaveMenuTick != 0u &&
                                                  tick - g_vcsRetrySaveMenuTick <= 1u);
            if (passed || saveMenu)
            {
                if (s_haveMarker)
                    std::cerr << "[retry] discarded marker after " << (passed ? "mission pass" : "save menu activity") << std::endl;
                s_haveMarker = false;
                s_promptAt = 0;
                s_wasOn = on;
            }
            if (on != 0u && s_wasOn == 0u && ped != 0u && tick - s_pedSince < 600u)
            {
                s_haveMarker = false;
                std::cerr << "[retry] vsync " << tick << ": flag set just after a load - not a mission start" << std::endl;
            }
            else if (on != 0u && s_wasOn == 0u && ped != 0u)
            {
                s_startedAt = tick;
                g_retryFailText = false;
                s_lostInventory = false;
                s_weaponDeadline = 0;
                s_inventory.equipped = rdram[ped + g.weapons.equipped];
                for (uint32_t i = 0; i < s_inventory.slots.size(); ++i)
                {
                    const uint32_t address = ped + g.weapons.slots + i * 0x1Cu;
                    s_inventory.slots[i] = {vcsRead32(rdram, address), vcsRead32(rdram, address + 8u),
                                            vcsRead32(rdram, address + 0xCu)};
                }
                const uint32_t veh = currentVehicle();
                std::memcpy(s_marker, rdram + (veh != 0u ? veh : ped) + 0x30u, 12);
                s_haveMarker = true;
                s_keyAtStart = key;
                s_promptAt = s_promptUntil = 0;
                std::cerr << "[retry] mission started at " << s_marker[0] << ", " << s_marker[1] << ", " << s_marker[2]
                          << std::endl;
            }
            if (s_haveMarker && (on != 0u || s_wasOn != 0u || s_promptAt != 0u) &&
                (playerState == 1u || playerState == 2u))
                s_lostInventory = true;
            if (on == 0u && s_wasOn != 0u && s_haveMarker)
            {
                // Death/arrest can be registered just after the script flag falls.
                s_shortMission = tick - s_startedAt < 300u;
                s_promptAt = tick + 180u; // after "MISSION FAILED" / a pass's own message
                s_promptPed = ped;
            }
            if (on != s_wasOn)
                std::cerr << "[retry] vsync " << tick << ": on-mission flag " << s_wasOn << " -> " << on
                          << (s_haveMarker ? " (marker kept)" : "") << std::endl;
            s_wasOn = on;
            if (s_promptAt != 0u && ped != s_promptPed)
            {
                s_promptAt = tick + 180u; // respawned: ask once the new player is up
                s_promptPed = ped;
                s_promptUntil = 0;
            }
            // PS2X_RETRY_SCREEN_TEST=<vsync> (scripted): open the screen then.
            if (static const char *s_rt = std::getenv("PS2X_RETRY_SCREEN_TEST"); s_rt != nullptr)
            {
                static bool s_done = false;
                if (!s_done && tick >= std::strtoull(s_rt, nullptr, 10))
                {
                    s_done = true;
                    s_promptUntil = 1u;
                    ps2RetryScreenOpen();
                }
            }
            // Wait for the game's respawn state to return to playing before
            // offering a retry or moving the player.
            static uint32_t s_playingFor = 0;
            static bool s_moveDue = false;
            {
                // And no cutscene or scripted sequence (the first-time hospital
                // tutorial after a wasted ran with the mission's own intro when
                // moved during it - owner run): bytes that read 1 during an
                // in-engine cutscene and 0 in every gameplay dump. Not yet known
                // which one each sequence uses, so all of them, logged while
                // they hold the retry, and given up on after 30 s.
                // (0x4083CD, seen in the cutscene and the hospital tutorial,
                // also stays set after an ordinary respawn with control back,
                // so it is not used: whether the player can move is judged
                // by the player moving - below.)
                const std::vector<uint32_t> &kCutsceneFlags = g.cutsceneFlags;
                static uint32_t s_heldFor = 0, s_heldLogged = 0;
                uint32_t held = 0u;
                for (uint32_t i = 0; i < kCutsceneFlags.size() && i < 31u; ++i)
                    if (rdram[kCutsceneFlags[i]] != 0u)
                        held |= 1u << i;
                const bool waiting = s_moveDue || s_promptAt != 0u;
                s_heldFor = held != 0u && waiting ? s_heldFor + 1u : 0u;
                if (held != 0u && waiting && held != s_heldLogged)
                {
                    s_heldLogged = held;
                    std::cerr << "[retry] vsync " << runtime->memory().gs().vsyncTick.load() << ": waiting for a cutscene to end (flags "
                              << held << ")" << std::endl;
                }
                if (held == 0u && s_heldLogged != 0u && waiting)
                    std::cerr << "[retry] vsync " << runtime->memory().gs().vsyncTick.load() << ": cutscene flags clear" << std::endl;
                if (held == 0u)
                    s_heldLogged = 0u;
                const bool controls = g.controlsEnabled == nullptr || g.controlsEnabled(rdram);
                const bool free = controls && (held == 0u || s_heldFor > 480u); // 8 s: the byte can stay set after a respawn with control back (owner run)
                s_playingFor = playerState == 0u && free ? s_playingFor + 1u : 0u;
            }
            // The marker starts the mission only on foot (owner: retried on a
            // moving bike, the mission did not start). In a vehicle, the
            // game's own exit is pressed (Triangle) behind the curtain until
            // the player is on foot, then the move; the curtain lifts after.
            static bool s_waitForManualExit = false;
            static uint64_t s_exitDeadline = 0, s_nextExitPress = 0, s_curtainUntil = 0;
            if (s_moveDue && s_exitDeadline != 0u && tick >= s_exitDeadline)
            {
                s_moveDue = false;
                s_exitDeadline = 0;
                s_curtainUntil = tick;
                // Give the player another choice after they get out manually.
                s_promptAt = tick + 180u;
                s_promptPed = ped;
                s_waitForManualExit = true;
                std::cerr << "[retry] vsync " << tick << ": vehicle exit timed out" << std::endl;
            }
            if (s_moveDue && s_playingFor >= 120u && ped != 0u)
            {
                if (currentVehicle() != 0u)
                {
                    if (s_exitDeadline == 0u)
                    {
                        s_exitDeadline = tick + 300u;
                        s_nextExitPress = tick;
                        ps2CurtainSet(true);
                        ps2AudioSetTransitionMute(true);
                        std::cerr << "[retry] vsync " << tick << ": in a vehicle - getting out first" << std::endl;
                    }
                    if (tick >= s_nextExitPress)
                    {
                        ps2PadInjectGamePress(12, 6); // Triangle: exit the vehicle
                        s_nextExitPress = tick + 20u;
                    }
                }
                else
                {
                    if (s_exitDeadline != 0u)
                        s_curtainUntil = tick + 45u;
                    s_exitDeadline = 0;

                    const bool startWeaponLoad = s_lostInventory && s_weaponDeadline == 0u;
                    if (startWeaponLoad)
                        s_weaponDeadline = tick + 300u;
                    // LCS weapon cheats request priority models and drain the
                    // queue before granting weapons. Check residency again
                    // after that native load. VCS keeps asynchronous requests.
                    const auto &weapons = g.weapons;
                    const bool modelsReady = !s_lostInventory ||
                        retryWeaponModelsReady(rdram, ctx, runtime, weapons, s_inventory,
                                               startWeaponLoad || weapons.loadRequestedFn == 0u);
                    if (!modelsReady && startWeaponLoad && weapons.loadRequestedFn != 0u)
                    {
                        g_lcsRetryRequestTail = weapons.requestFn;
                        g_lcsRetryLoadTail = weapons.loadRequestedFn;
                    }
                    if (!modelsReady)
                    {
                        if (tick >= s_weaponDeadline)
                        {
                            g_lcsRetryModelRequests.clear();
                            g_lcsRetryRequestTail = g_lcsRetryLoadTail = 0u;
                            s_moveDue = false;
                            s_weaponDeadline = 0;
                            s_promptAt = tick + 180u;
                            s_promptPed = ped;
                            std::cerr << "[retry] vsync " << tick << ": waiting for weapon models timed out" << std::endl;
                        }
                    }
                    else
                    {
                        if (s_lostInventory)
                        {
                            retryRestoreWeapons(rdram, ctx, runtime, g.weapons, s_inventory, ped);
                            std::cerr << "[retry] restored mission-start weapons" << std::endl;
                        }
                        s_moveDue = false;
                        s_weaponDeadline = 0;
                        std::memcpy(rdram + ped + 0x30u, s_marker, 12);
                        std::cerr << "[retry] back on foot to " << s_marker[0] << ", " << s_marker[1] << ", " << s_marker[2]
                                  << std::endl;
                    }
                }
            }
            if (s_curtainUntil != 0u && tick >= s_curtainUntil)
            {
                s_curtainUntil = 0;
                ps2CurtainSet(false);
                ps2AudioSetTransitionMute(false);
            }
            // VCS uses the native pad lock. LCS retains the movement check
            // to wait out its first-time respawn tutorials.
            static float s_settledAt[3] = {0.0f, 0.0f, 0.0f};
            static bool s_inControl = false;
            if (s_playingFor < 120u || ped == 0u)
                s_inControl = false;
            else if (g.controlsEnabled != nullptr)
                s_inControl = true;
            else
            {
                float q[3];
                const uint32_t veh = currentVehicle();
                std::memcpy(q, rdram + (veh != 0u ? veh : ped) + 0x30u, 12);
                if (s_playingFor == 120u)
                    std::memcpy(s_settledAt, q, 12);
                const float dx = q[0] - s_settledAt[0], dy = q[1] - s_settledAt[1];
                // No time limit: the busted tutorial holds the player still for
                // longer than 10 s, and a timeout opened the screen during it
                // (owner run).
                if (!s_inControl && dx * dx + dy * dy > 1.0f)
                {
                    s_inControl = true;
                    if (s_promptAt != 0u || s_moveDue)
                        std::cerr << "[retry] vsync " << tick << ": in control (moved)" << std::endl;
                }
            }
            if (s_promptAt != 0u && tick >= s_promptAt && s_promptUntil == 0u && !s_inControl && tick % 300u == 0u)
            {
                uint32_t held = 0u;
                for (uint32_t i = 0; i < g.cutsceneFlags.size() && i < 31u; ++i)
                    if (rdram[g.cutsceneFlags[i]] != 0u)
                        held |= 1u << i;
                std::cerr << "[retry] vsync " << tick << ": waiting to ask - player state " << int(playerState)
                          << ", cutscene flags " << held << ", settled " << s_playingFor << " frames, ped " << (ped != 0u)
                          << std::endl;
            }
            if (s_waitForManualExit && currentVehicle() == 0u)
                s_waitForManualExit = false;
            if (s_promptAt != 0u && tick >= s_promptAt && s_promptUntil == 0u && s_inControl &&
                !s_waitForManualExit)
            {
                if (key != s_keyAtStart || on != 0u || ped == 0u || (s_shortMission && !s_lostInventory))
                    s_promptAt = 0; // passed (or a new mission already): nothing to retry
                else if (!g_retryFailText && !s_lostInventory && g_retryTextGet)
                {
                    s_promptAt = 0; // neither failed nor wasted or busted: a side job that just ended
                    std::cerr << "[retry] vsync " << tick << ": ended without failing" << std::endl;
                }
                else
                {
                    s_promptUntil = 1u; // the screen is up
                    ps2RetryScreenOpen();
                    std::cerr << "[retry] vsync " << tick << ": mission failed: offering a retry" << std::endl;
                }
            }
            // While the screen is up the world stands still: the timer's user
            // pause (0x3D9CB4, CTimer::StartUserPause 0x2B50B8 sets it - the
            // pause menu's own pause, under which its menu sounds still play;
            // slowing the game speed instead also stopped the sounds). Ended
            // by the screen itself the moment a choice is made
            // (lcsRetryUnfreeze): the game can be in a loading wait behind
            // the screen, where this frame code does not run (owner run
            // 2026-12-01: stuck on "Loading...").
            if (ps2RetryScreenIsOpen())
            {
                if (!g_lcsRetryFrozen.exchange(true))
                    { g_retryUserPause = g.userPause; ps2RetryScreenSetCloseHook(&lcsRetryUnfreeze); }
                rdram[g.userPause] = 1u;
            }
            // The screen's sounds, as the game's own menu sounds (the pause
            // menu calls 0x2A2120(audio 0x3D99E0, id, 0) with ids 0xC3-0xC5).
            for (int sound; (sound = ps2RetryScreenTakeSound()) != 0;)
            {
                const uint32_t sp = (getRegU32(ctx, 29) - 0x400u) & ~0xFu;
                lcsCallGuest(rdram, ctx, runtime, g.soundFn, sp, {g.soundObj, g.soundIds[sound & 3], 0u});
            }
            if (s_promptUntil != 0u)
            {
                const int choice = ps2RetryScreenTakeChoice();
                if (choice > 0)
                {
                    s_moveDue = true; // once playing (above), not mid respawn
                    std::cerr << "[retry] vsync " << tick << ": confirm" << std::endl;
                    s_promptAt = s_promptUntil = 0;
                }
                else if (choice < 0)
                {
                    std::cerr << "[retry] cancel" << std::endl;
                    s_promptAt = s_promptUntil = 0;
                }
            }
        }
    }

    uint32_t lcsPlayerVehicleConst(const uint8_t *rdram) { return lcsPlayerVehicle(const_cast<uint8_t *>(rdram)); }
    uint32_t lcsPlayerPedConst(const uint8_t *rdram) { return lcsPlayerPed(rdram); }
    const RetryGame kLcsRetry{0x003CF0F4u, 0x003D9C10u, 0x003D9F18u, 0x00408E40u, 0x003D9BC8u, 0xE8u, 0x003D9CB4u,
                              0x002A2120u, 0x003D99E0u, {0u, 0xC3u, 0xC4u, 0xC5u},
                              {0x003D8BDCu, 0x003D9DC0u, 0x003DA010u, 0x003D5AC0u}, &lcsPlayerPedConst, &lcsPlayerVehicleConst, nullptr,
                              {0x594u, 0x6B8u, 37u, 0x34F2F0u, 0x18B400u, 0x1E1180u, 0x1E13A0u,
                               0u, 0x003D0CC8u, 0u, 0x18F648u}, 0u};

    // VCS: the same retry with VCS's addresses - script variables *0x48741C,
    // "on a mission" offset at 0x4CD3D4 (owner F8 dumps, on a mission / after
    // a failure), passed-mission key 0x4CD1C0 ("JER_A03" in a save after
    // Conduct Unbecoming), players 0x4E4910 / index 0x4CD128, user pause
    // 0x4CD2AC, front-end sound 0x2FA808(0x520D60, id, 0) with the menu's
    // 0xC4..0xC6 (owner check), cutscene flag 0x6F4D14.
    uint32_t vcsPlayerVehicleFn(const uint8_t *rdram)
    {
        // Retry needs to wait for the ped to leave any seat. The native
        // state check rejects pointers that survive a vehicle exit.
        const uint32_t ped = vcsPlayerPed(rdram);
        const uint32_t vehicle = ped != 0u ? vcsRead32(rdram, ped + 0x480u) : 0u;
        return vehicle >= 0x00100000u && vehicle <= PS2_RAM_SIZE - 0x3Cu ? vehicle : 0u;
    }
    bool vcsRetryControlsEnabled(const uint8_t *rdram)
    {
        // CPad::GetPad (0x2852A8), DisablePlayerControls (0x285E08).
        const uint32_t pad = 0x005147A8u + uint32_t(rdram[0x004CD128u]) * 0xD4u;
        uint16_t disabled;
        std::memcpy(&disabled, rdram + pad + 0x96u, sizeof(disabled));
        return disabled == 0u;
    }
    const RetryGame kVcsRetry{0x0048741Cu, 0x004CD3D4u, 0x004CD1C0u, 0x004E4910u, 0x004CD128u, 0xE0u, 0x004CD2ACu,
                              0x002FA808u, 0x00520D60u, {0u, 0xC4u, 0xC5u, 0xC6u}, {0x006F4D14u}, &vcsPlayerPed,
                              &vcsPlayerVehicleFn, &vcsRetryControlsEnabled,
                              {0x578u, 0x789u, 48u, 0x407120u, 0x3CB900u, 0x1FFE90u, 0x200168u,
                               0x3CBA78u, 0u, 0x004ABBD8u, 0u}, 0x219D50u};
    void vcsMissionRetryFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_lcsRdram.store(rdram, std::memory_order_release); // for the screen's unpause hook
        missionRetryFrame(rdram, ctx, runtime, kVcsRetry);
    }

    // The US game prepares card 0 from 0x1081C8 and saves from 0x1081DC.
    // Both operations can wait on the guest scheduler, so run them as guest
    // tail calls on successive frames.
    constexpr uint32_t kVcsSaveStorage = 0x00510480u;
    constexpr uint32_t kVcsSaveFlag = 0x0048A664u;
    // Native save header 0x3ACA14 reads the current area. Viceport's
    // safehouse changes from area 2 to 0 at the end of its door transition.
    constexpr uint32_t kVcsCurrentArea = 0x00489F7Cu;
    constexpr uint32_t kVcsPrepareSave = 0x00276BF0u;
    constexpr uint32_t kVcsWriteSave = 0x002778A8u;
    constexpr uint32_t kVcsSaveName = 0x003ADFF8u;
    constexpr uint32_t kVcsSaveClock = 0x0024D5B8u;
    constexpr uint32_t kVcsResumeFlagOffset = 0x10u;
    constexpr uint32_t kVcsLoadScriptGlobals = 0x0025A348u;
    constexpr uint32_t kVcsSpawnPositionOffset = 0x2B8u;
    constexpr uint32_t kVcsRecordedPositionOffset = 0xAA4u;
    constexpr uint32_t kVcsRegisterMissionPassed = 0x00184D18u;
    constexpr uintmax_t kVcsSaveSize = 98304u;
    enum class VcsSaveStage { Idle, Prepared, Writing };
    VcsSaveStage g_vcsSaveStage = VcsSaveStage::Idle;
    PS2Runtime::RecompiledFunction g_vcsOriginalSave = nullptr;
    PS2Runtime::RecompiledFunction g_vcsOriginalPrepareSave = nullptr;
    PS2Runtime::RecompiledFunction g_vcsOriginalLoadScriptGlobals = nullptr;
    PS2Runtime::RecompiledFunction g_vcsOriginalSaveName = nullptr;
    PS2Runtime::RecompiledFunction g_vcsOriginalSaveClock = nullptr;
    PS2Runtime::RecompiledFunction g_vcsOriginalMissionPassed = nullptr;
    uint32_t g_vcsResumeFlagAt = 0;
    uint32_t g_vcsResumeFlagBefore = 0;
    uint64_t g_vcsSaveAt = 0;
    uint32_t g_vcsSavePed = 0;
    uint32_t g_vcsSaveStack = 0;
    bool g_vcsAutosaveAvailable = false;

    std::filesystem::path vcsSaveDirectory()
    {
        return PS2Runtime::getIoPaths().mcRoot / "BASLUS-21590GTA40001";
    }

    bool vcsProtectAutosaveSlot()
    {
        namespace fs = std::filesystem;
        const auto dir = vcsSaveDirectory();
        const auto save = dir / "1 Autosave";
        const auto backup = dir.parent_path() / ".vcs-autosave.previous";
        std::error_code ec;
        if (!fs::exists(dir, ec))
            return !ec;
        if (fs::file_size(backup, ec) == kVcsSaveSize && fs::file_size(save, ec) != kVcsSaveSize)
        {
            if (!fs::copy_file(backup, save, fs::copy_options::overwrite_existing, ec))
                return false;
        }
        ec.clear();
        fs::path manual;
        std::array<bool, 11> used{};
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        {
            const auto name = it->path().filename().string();
            for (int slot = 1; slot <= 10; ++slot)
            {
                if (name.rfind(std::to_string(slot) + " ", 0) != 0)
                    continue;
                used[slot] = true;
                if (slot == 1 && name != "1 Autosave")
                {
                    if (!manual.empty())
                        return false;
                    manual = it->path();
                }
                break;
            }
        }
        if (ec)
            return false;
        if (!manual.empty())
        {
            const auto freeSlot = std::find(used.begin() + 2, used.end(), false);
            if (freeSlot == used.end())
                return false;
            const auto destination = dir / (std::to_string(freeSlot - used.begin()) + manual.filename().string().substr(1));
            for (unsigned suffix = 0; suffix < 100; ++suffix)
            {
                const auto backups = ps2ConfigDirectory() / "save_backups" / "vcs" / std::to_string(suffix);
                fs::create_directories(backups, ec);
                if (ec)
                    return false;
                if (fs::copy_file(manual, backups / manual.filename(), ec))
                {
                    fs::rename(manual, destination, ec);
                    if (!ec)
                        std::cerr << "[vcs:autosave] manual slot moved to " << destination.filename() << std::endl;
                    break;
                }
                if (ec != std::errc::file_exists)
                    return false;
                ec.clear();
            }
            if (fs::exists(manual, ec) || ec)
                return false;
        }
        if (!fs::exists(save, ec))
            return !ec;
        return fs::file_size(save, ec) == kVcsSaveSize &&
               fs::copy_file(save, backup, fs::copy_options::overwrite_existing, ec);
    }

    void vcsAutosaveName(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_vcsSaveStage == VcsSaveStage::Writing && getRegU32(ctx, 31) == 0x002778E0u)
        {
            std::memcpy(rdram + 0x0070F058u, "1 Autosave", sizeof("1 Autosave"));
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        g_vcsOriginalSaveName(rdram, ctx, runtime);
    }

    void vcsAutosaveClock(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // A manual save advances time even when autosave is enabled.
        if (g_vcsSaveStage == VcsSaveStage::Writing && getRegU32(ctx, 31) == 0x003ADF78u)
        {
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        g_vcsOriginalSaveClock(rdram, ctx, runtime);
    }

    void vcsSaveWithSlotGuard(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_vcsAutosaveAvailable && ps2HostSettings().autosave &&
            g_vcsSaveStage != VcsSaveStage::Writing && getRegU32(ctx, 5) == 0u)
        {
            // Reject before the game removes the current slot file.
            const uint32_t failed = 0x18u;
            std::memcpy(rdram + kVcsSaveStorage + 0x54u, &failed, sizeof(failed));
            ps2ShowNotice("AUTOSAVE SLOT", "Slot 1 is for autosaves. Please save to slots 2-10.");
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        g_vcsOriginalSave(rdram, ctx, runtime);
    }

    void vcsPrepareSaveCard(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // The save/load UI polls the card while its script holds the
        // mission flag. The autosave tail calls the original directly.
        const uint32_t caller = getRegU32(ctx, 31);
        if (caller >= 0x001074A8u && caller < 0x00108DC0u)
        {
            g_vcsRetrySaveMenuTick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
            g_vcsCardUiAtMs.store(lcsNowMs());
        }
        g_vcsOriginalPrepareSave(rdram, ctx, runtime);
    }

    void vcsAutosaveMissionPassed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_vcsRetryPassSerial;
        // This script opcode records the mission name and increments the
        // pass counter. The load path restores those fields separately.
        if (g_vcsAutosaveAvailable && ps2HostSettings().autosave)
        {
            g_vcsSavePed = vcsPlayerPed(rdram);
            g_vcsSaveAt = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed) + 240u;
            std::cerr << "[vcs:autosave] mission passed, queued slot 1" << std::endl;
        }
        g_vcsOriginalMissionPassed(rdram, ctx, runtime);
    }

    void vcsLoadAutosavePosition(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kScriptHeaderBytes = 12u;
        constexpr uint32_t kScriptTag = 0x00524353u; // SCR
        const uint32_t block = getRegU32(ctx, 4);
        if (getRegU32(ctx, 31) == 0x003ADC10u && block >= 0x00100000u &&
            block <= PS2_RAM_SIZE - kScriptHeaderBytes && vcsRead32(rdram, block) == kScriptTag &&
            ps2_stubs::memoryCardLastRead().ends_with("/BASLUS-21590GTA40001/1 Autosave"))
        {
            const uint32_t globals = block + kScriptHeaderBytes;
            const uint32_t size = vcsRead32(rdram, block + 8u);
            std::array<float, 3> position{};
            if (size >= kVcsRecordedPositionOffset + sizeof(position) && size <= PS2_RAM_SIZE - globals)
            {
                std::memcpy(position.data(), rdram + globals + kVcsRecordedPositionOffset, sizeof(position));
                if (position != std::array<float, 3>{} &&
                    std::all_of(position.begin(), position.end(), [](float v) { return std::isfinite(v); }))
                {
                    // The save has passed its checksum check. Correct the
                    // in-memory spawn before the script loader can yield.
                    std::memcpy(rdram + globals + kVcsSpawnPositionOffset, position.data(), sizeof(position));
                    std::cerr << "[vcs:autosave] loading at " << position[0] << ", " << position[1] << ", " << position[2]
                              << std::endl;
                }
            }
        }
        g_vcsOriginalLoadScriptGlobals(rdram, ctx, runtime);
    }

    void vcsInstallAutosave(PS2Runtime &runtime)
    {
        g_vcsOriginalLoadScriptGlobals = runtime.lookupFunction(kVcsLoadScriptGlobals);
        if (g_vcsOriginalLoadScriptGlobals)
            runtime.replaceFunction(kVcsLoadScriptGlobals, &vcsLoadAutosavePosition);
        g_vcsOriginalSave = runtime.lookupFunction(kVcsWriteSave);
        g_vcsOriginalPrepareSave = runtime.lookupFunction(kVcsPrepareSave);
        if (g_vcsOriginalPrepareSave)
            runtime.replaceFunction(kVcsPrepareSave, &vcsPrepareSaveCard);
        g_vcsOriginalSaveName = runtime.lookupFunction(kVcsSaveName);
        g_vcsOriginalSaveClock = runtime.lookupFunction(kVcsSaveClock);
        g_vcsOriginalMissionPassed = runtime.lookupFunction(kVcsRegisterMissionPassed);
        g_vcsAutosaveAvailable = g_vcsOriginalSave && g_vcsOriginalSaveName && g_vcsOriginalSaveClock &&
                                 g_vcsOriginalMissionPassed && g_vcsOriginalPrepareSave &&
                                 runtime.replaceFunction(kVcsWriteSave, &vcsSaveWithSlotGuard) &&
                                 runtime.replaceFunction(kVcsSaveName, &vcsAutosaveName) &&
                                 runtime.replaceFunction(kVcsSaveClock, &vcsAutosaveClock) &&
                                 runtime.replaceFunction(kVcsRegisterMissionPassed, &vcsAutosaveMissionPassed);
        std::cerr << "[vcs:autosave] " << (g_vcsAutosaveAvailable ? "installed" : "native entry points unavailable")
                  << std::endl;
    }

    void vcsAutosaveTail(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_vcsAutosaveAvailable)
            return;
        const uint32_t returnPc = getRegU32(ctx, 31);
        if (returnPc != 0x0029DB84u && returnPc != 0x0029F8C0u && returnPc != 0x0021EBB8u)
            return;
        const uint32_t stack = getRegU32(ctx, 29);
        const uint64_t tick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
        static uint64_t s_lastTick = ~0ull;
        if (tick == s_lastTick || (g_vcsSaveStage != VcsSaveStage::Idle && stack != g_vcsSaveStack))
            return;
        s_lastTick = tick;
        if (g_vcsSaveStage == VcsSaveStage::Writing)
        {
            const uint32_t zero = 0;
            std::memcpy(rdram + kVcsSaveFlag, &zero, sizeof(zero));
            std::memcpy(rdram + g_vcsResumeFlagAt, &g_vcsResumeFlagBefore, sizeof(g_vcsResumeFlagBefore));
            g_vcsSaveStage = VcsSaveStage::Idle;
            const auto dir = vcsSaveDirectory();
            const auto save = dir / "1 Autosave";
            const auto backup = dir.parent_path() / ".vcs-autosave.previous";
            std::error_code ec;
            const bool saved = vcsRead32(rdram, kVcsSaveStorage + 0x54u) == 0x1Bu &&
                               std::filesystem::file_size(save, ec) == kVcsSaveSize;
            if (!saved && std::filesystem::file_size(backup, ec) == kVcsSaveSize)
                std::filesystem::copy_file(backup, save, std::filesystem::copy_options::overwrite_existing, ec);
            std::cerr << "[vcs:autosave] " << (saved ? "saved slot 1" : "save failed") << " at "
                      << unsigned(rdram[0x004CD148u]) << ":" << unsigned(rdram[0x004CD149u]) << std::endl;
            if (saved)
                ps2ShowNotice("AUTOSAVE", "Saved to slot 1.", 5.0, true);
            return;
        }

        static uint64_t s_safeSince = 0;
        const uint32_t ped = vcsPlayerPed(rdram);
        if (!ps2HostSettings().autosave || ped == 0u || ped != g_vcsSavePed)
            g_vcsSaveAt = 0;
        if (static const char *test = std::getenv("PS2X_AUTOSAVE_TEST"); test && ps2HostSettings().autosave && ped)
        {
            static bool triggered = false;
            if (!triggered && tick >= std::strtoull(test, nullptr, 10))
            {
                triggered = true;
                g_vcsSavePed = ped;
                g_vcsSaveAt = tick;
            }
        }
        const uint32_t scripts = vcsRead32(rdram, kVcsRetry.scriptSpacePtr);
        const uint32_t flag = vcsRead32(rdram, kVcsRetry.missionFlagOffset);
        const bool scriptsReady = scripts >= 0x00100000u &&
                                  scripts <= PS2_RAM_SIZE - kVcsResumeFlagOffset - sizeof(uint32_t) &&
                                  flag <= PS2_RAM_SIZE - scripts - sizeof(uint32_t);
        const bool hasControl = ped && scriptsReady && vcsRead32(rdram, scripts + flag) == 0u &&
                                !vcsPauseMenuOpen(rdram) && !vcsInCutscene(rdram) &&
                                vcsRetryControlsEnabled(rdram) &&
                                rdram[kVcsRetry.playerInfo + uint32_t(rdram[kVcsRetry.playerIndex]) * 0x190u +
                                      kVcsRetry.playerStateOffset] == 0u;
        const bool safe = ps2HostSettings().autosave && hasControl &&
                          vcsRead32(rdram, kVcsCurrentArea) == 0u;
        // Keep the queue pending until the mission and any door or cutscene
        // transition have given the player control for a continuous interval.
        if (!safe)
            s_safeSince = 0;
        else if (s_safeSince == 0u)
            s_safeSince = tick;
        if (g_vcsSaveStage == VcsSaveStage::Prepared)
        {
            if (!safe || ped != g_vcsSavePed)
            {
                g_vcsSaveStage = VcsSaveStage::Idle;
                return;
            }
            const uint32_t one = 1u;
            // Manual saves carry this script resume flag. An exterior save
            // without it runs the opening mission on reload, even when its
            // progress data and checksum are valid. Set it only while saving.
            g_vcsResumeFlagAt = scripts + kVcsResumeFlagOffset;
            g_vcsResumeFlagBefore = vcsRead32(rdram, g_vcsResumeFlagAt);
            std::memcpy(rdram + g_vcsResumeFlagAt, &one, sizeof(one));
            std::memcpy(rdram + kVcsSaveFlag, &one, sizeof(one));
            g_vcsSaveAt = 0;
            g_vcsSaveStage = VcsSaveStage::Writing;
            SET_GPR_U32(ctx, 4, kVcsSaveStorage);
            SET_GPR_U32(ctx, 5, 0u);
            ctx->pc = kVcsWriteSave;
            g_vcsOriginalSave(rdram, ctx, runtime);
            return;
        }
        if (!safe || tick - s_safeSince < 30u || !g_vcsSaveAt || tick < g_vcsSaveAt)
            return;
        if (!vcsProtectAutosaveSlot())
        {
            g_vcsSaveAt = 0;
            std::cerr << "[vcs:autosave] could not reserve slot 1 safely" << std::endl;
            ps2ShowNotice("AUTOSAVE", "Could not reserve slot 1. Your saves were kept.");
            return;
        }
        g_vcsSaveStack = stack;
        g_vcsSaveStage = VcsSaveStage::Prepared;
        SET_GPR_U32(ctx, 4, kVcsSaveStorage);
        SET_GPR_U32(ctx, 5, 0u);
        ctx->pc = kVcsPrepareSave;
        std::cerr << "[vcs:autosave] vsync " << tick << ": preparing slot 1 outdoors at "
                  << unsigned(rdram[0x004CD148u]) << ":" << unsigned(rdram[0x004CD149u]) << std::endl;
        g_vcsOriginalPrepareSave(rdram, ctx, runtime);
    }

    void lcsAutosaveFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        lcsDoorExitFrame(rdram);
        // PS2X_SLOT1_GUARD_TEST=<vsync> (scripted): a manual save to slot 1, as
        // the card sees it, to show the refusal message.
        if (static const char *s_guard = std::getenv("PS2X_SLOT1_GUARD_TEST"); s_guard != nullptr)
        {
            static bool s_done = false;
            if (!s_done && runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed) >= std::strtoull(s_guard, nullptr, 10))
            {
                s_done = true;
                std::cerr << "[autosave] guard test: " << lcsCardWriteGuard("/BASLUS-21423GTA30001/1: Test") << std::endl;
            }
        }
        // PS2X_AUTOSAVE_TEST=<vsync> (research): autosave once at that vsync.
        if (static const char *s_test = std::getenv("PS2X_AUTOSAVE_TEST"); s_test != nullptr)
        {
            static bool s_done = false;
            if (!s_done && runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed) >= std::strtoull(s_test, nullptr, 10))
            {
                s_done = true;
                g_lcsAutosaveRequest.store(true);
            }
        }
        // The card writes land over the next frames: rename once the slot
        // file has stopped growing (checked every half second).
        if (g_lcsAutosaveRenamePending)
        {
            static uintmax_t s_lastSize = 0;
            static uint64_t s_nextCheck = 0;
            const uint64_t tick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
            if (tick >= s_nextCheck)
            {
                s_nextCheck = tick + 30u;
                const std::filesystem::path dir = PS2Runtime::getIoPaths().mcRoot / "BASLUS-21423GTA30001";
                std::error_code ec;
                uintmax_t size = 0;
                for (const auto &e : std::filesystem::directory_iterator(dir, ec))
                {
                    const std::string name = ps2_stubs::memoryCardName(e.path());
                    if (name.rfind("1: ", 0) == 0 && name != "1: Autosave")
                        size = e.file_size(ec);
                }
                if (size > 0u && size == s_lastSize)
                {
                    g_lcsAutosaveRenamePending = false;
                    s_lastSize = 0;
                    if (lcsRenameAutosaveFile())
                        ps2ShowNotice("AUTOSAVE", "Saved to slot 1.", 5.0, true);
                    g_lcsAutosaveSaving.store(false);
                    // The "saving" flag set before the save: the menu clears it
                    // right after (0x339714); it was left set here.
                    std::memset(rdram + 0x003D505Cu, 0, 4);
                    if (g_lcsClockSaved)
                    {
                        g_lcsClockSaved = false;
                        std::cerr << "[autosave] clock " << vcsRead32(rdram, 0x003D9B74u) << ":" << vcsRead32(rdram, 0x003D9B80u)
                                  << " put back to " << g_lcsClockWas[0] << ":" << g_lcsClockWas[1] << std::endl;
                        std::memcpy(rdram + 0x003D9B74u, &g_lcsClockWas[0], 4);
                        std::memcpy(rdram + 0x003D9B80u, &g_lcsClockWas[1], 4);
                    }
                    if (g_lcsSavePointAt != 0u)
                    {
                        std::memcpy(rdram + g_lcsSavePointAt, g_lcsSavePointWas, 12);
                        g_lcsSavePointAt = 0;
                    }
                }
                else
                    s_lastSize = size;
            }
        }
        // PS2X_GLOBALS_LOG=<dir> (playtest research): every second, the game's
        // globals 0x3C0000-0x410000 to <dir>/g_<vsync>.bin and a line in
        // <dir>/index.txt (vsync, position, area, F7 marks) - two drives
        // compared around the moment something breaks.
        if (static const char *s_gl = std::getenv("PS2X_GLOBALS_LOG"); s_gl != nullptr)
        {
            static uint64_t s_nextAt = 0;
            static int s_marks = 0;
            s_marks += ps2PadTakeMarks();
            const uint64_t tick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
            const uint32_t ped = lcsPlayerPed(rdram);
            if (tick >= s_nextAt && ped != 0u)
            {
                s_nextAt = tick + 60u;
                std::error_code ec;
                std::filesystem::create_directories(s_gl, ec);
                const std::string dir(s_gl);
                if (FILE *f = std::fopen((dir + "/g_" + std::to_string(tick) + ".bin").c_str(), "wb"))
                {
                    std::fwrite(rdram + 0x003C0000u, 1, 0x50000u, f);
                    std::fclose(f);
                }
                float q[3];
                const uint32_t veh = lcsPlayerVehicle(rdram);
                std::memcpy(q, rdram + (veh != 0u ? veh : ped) + 0x30u, 12);
                if (FILE *f = std::fopen((dir + "/index.txt").c_str(), "a"))
                {
                    std::fprintf(f, "%llu %.1f %.1f %.1f area %u marks %d\n", static_cast<unsigned long long>(tick), q[0], q[1],
                                 q[2], vcsRead32(rdram, 0x003DA048u), s_marks);
                    std::fclose(f);
                }
                s_marks = 0;
            }
        }
        // PS2X_PED_FLOAT_TEST=<vsync>:<offset hex>=<value> (scripted research):
        // write a float into the player ped once (e.g. its health, to be wasted).
        if (static const char *s_pf = std::getenv("PS2X_PED_FLOAT_TEST"); s_pf != nullptr)
        {
            static bool s_done = false;
            unsigned long long v = 0;
            unsigned off = 0;
            float val = 0.0f;
            const uint32_t ped = lcsPlayerPed(rdram);
            if (!s_done && std::sscanf(s_pf, "%llu:%x=%f", &v, &off, &val) == 3 && ped != 0u && off < 0x1000u &&
                runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed) >= v)
            {
                s_done = true;
                std::memcpy(rdram + ped + off, &val, 4);
                std::cerr << "[test] ped +0x" << std::hex << off << std::dec << " = " << val << std::endl;
            }
        }
        testTeleport(rdram, runtime, lcsPlayerPed(rdram), lcsPlayerVehicle(rdram));
        missionRetryFrame(rdram, ctx, runtime, kLcsRetry);
        g_lcsChallenges.frame(rdram, ps2AchievementsCheating());
        // A mission pass: the game records the passed mission's name key at
        // 0x3D9F18 (the save files are named after it). Loading a save sets it
        // too, but a load also makes a new player ped - so a change with the
        // same ped is a pass. The save follows a few seconds later, after the
        // "mission passed" message (owner: DE style, slot 1).
        {
            static std::string s_lastKey;
            static uint32_t s_lastPed = 0;
            static uint64_t s_saveAt = 0;
            const uint64_t tick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
            // PS2X_MISSION_PASS_TEST=<vsync> (scripted): fake a pass by naming
            // a new last-passed mission, as the game does on a pass.
            if (static const char *s_pass = std::getenv("PS2X_MISSION_PASS_TEST"); s_pass != nullptr)
            {
                static bool s_done = false;
                if (!s_done && tick >= std::strtoull(s_pass, nullptr, 10))
                {
                    s_done = true;
                    std::memcpy(rdram + 0x003D9F18u, "TESTPAS", 8);
                }
            }
            const uint32_t ped = lcsPlayerPed(rdram);
            const std::string key(reinterpret_cast<const char *>(rdram + 0x003D9F18u),
                                  strnlen(reinterpret_cast<const char *>(rdram + 0x003D9F18u), 8));
            if (ped != 0u && ped == s_lastPed && !key.empty() && key != s_lastKey && !s_lastKey.empty() &&
                ps2HostSettings().autosave)
            {
                std::cerr << "[autosave] mission passed (" << s_lastKey << " -> " << key << "); saving shortly" << std::endl;
                s_saveAt = tick + 240u;
            }
            // A load (a new player ped): the autosave made outside gets its
            // radar back. The load opens the slot file just before.
            if (ped != 0u && ped != s_lastPed) // a load, or the start-up auto-load
            {
                const std::string loaded = ps2_stubs::memoryCardLastRead();
                const bool autosave = loaded.size() >= 11u && loaded.compare(loaded.size() - 11u, 11u, "1: Autosave") == 0;
                if (!autosave)
                    lcsRememberSafehouse(rdram, "load");
                if (autosave)
                {
                    float at[3];
                    std::memcpy(at, rdram + ped + 0x30u, 12);
                    const bool outside = lcsAutosaveWasOutside(at);
                    if (outside && lcsStartDoorExit(rdram))
                    {
                        // The game's own exit is under way (lcsDoorExitFrame).
                    }
                    else if (outside)
                    {
                        const uint32_t zero = 0u;
                        std::memcpy(rdram + 0x003D9E08u, &zero, 4);
                        // And the current area (0x3DA048, 0 = outdoors; the
                        // game sets it with the flag above): the load leaves
                        // it at the safehouse interior, which outdoors gave
                        // interior lighting and hid outdoor buildings (owner
                        // run 2026-12-01). 0x28CE60 reads it the same way.
                        std::memcpy(rdram + 0x003DA048u, &zero, 4);
                        std::cerr << "[autosave] loaded the autosave (made outside): radar on, area outdoors" << std::endl;
                    }
                }
            }
            if (ped != 0u)
            {
                s_lastKey = key;
                s_lastPed = ped;
            }
            if (s_saveAt != 0u && tick >= s_saveAt && ped != 0u)
            {
                s_saveAt = 0;
                g_lcsAutosaveRequest.store(true);
            }
        }
        if (!g_lcsAutosaveRequest.exchange(false))
            return;
        if (lcsPlayerPed(rdram) == 0u)
            return;
        lcsProtectSlot1();
        // The menu's checks run as host calls (they do not wait); the save
        // itself waits on the card, which switches guest threads - inside a
        // host call that unwinds it half done - so it runs as a real guest
        // call: a tail call at the end of this frame hook (lcsAutosaveTail).
        const uint32_t sp = (getRegU32(ctx, 29) - 0x400u) & ~0xFu;
        const uint32_t check = lcsCallGuest(rdram, ctx, runtime, 0x002D0200u, sp, {kLcsSaveStorage, 0u});
        lcsCallGuest(rdram, ctx, runtime, 0x002D0FE8u, sp, {kLcsSaveStorage, 0u});
        const uint32_t one = 1u;
        std::memcpy(rdram + 0x003D505Cu, &one, 4);
        std::cerr << "[autosave] check " << check << ", card status " << vcsRead32(rdram, kLcsSaveStorage + 0x54u)
                  << "; saving to slot 1" << std::endl;
        g_lcsAutosaveTailCall = true;
        g_lcsAutosaveRenamePending = true;
    }

    // The help texts' pictures in Liberty City Stories are characters: the cells
    // after the symbols (0xE0..0xE6), then seven accented ones no text uses.
    // Not 0xE8 and 0xE9: the game draws them as "~" and "^" (0x1652A4).
    constexpr uint8_t kLcsHelpCodes[] = {0xE7, 0xEA, 0xEB, 0xEC, 0xED, 0xEE, 0xEF,
                                         0xC0, 0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC8, 0xC9};

    std::string lcsHelpPicture(int slot)
    {
        return std::string(1, static_cast<char>(kLcsHelpCodes[slot]));
    }

    // Their widths: a table of halfwords per font (0x346 bytes each, from the
    // space) at 0x38D148, in the program's data. The symbols' own width.
    void lcsHelpWidths(uint8_t *rdram)
    {
        static bool s_done = false;
        if (std::exchange(s_done, true))
            return;
        for (uint32_t font = 0; font < 2u; ++font)
        {
            const uint32_t widths = 0x0038D148u + font * 0x346u;
            uint16_t symbol, letter;
            std::memcpy(&symbol, rdram + widths + (0xE0u - 0x20u) * 2u, 2);
            std::memcpy(&letter, rdram + widths + ('W' - 0x20u) * 2u, 2);
            for (const uint8_t code : kLcsHelpCodes)
                std::memcpy(rdram + widths + (code - 0x20u) * 2u, code >= 0xE0u ? &symbol : &letter, 2);
        }
    }

    void lcsRadioFrame(uint8_t *rdram)
    {
        static const bool s_trace = std::getenv("PS2X_RADIO_TRACE") != nullptr;
        {
            // PS2X_RADIO_OFF_FRAME=<presented frame>: switch the runtime radio off
            // then, as the D-pad Down hold would (scripted tests cannot hold it).
            static const uint64_t s_offFrame = std::getenv("PS2X_RADIO_OFF_FRAME")
                                                   ? std::strtoull(std::getenv("PS2X_RADIO_OFF_FRAME"), nullptr, 10)
                                                   : 0u;
            static bool s_done = false;
            if (s_offFrame != 0u && !s_done && g_ps2PresentedFrameCounter.load(std::memory_order_relaxed) >= s_offFrame)
            {
                s_done = true;
                ps2MusicStationSetRadioOff(true);
            }
        }
        const uint32_t vehicle = lcsPlayerVehicle(rdram);
        const bool valid = vehicle >= 0x00100000u && vehicle + kLcsRadioField < PS2_RAM_SIZE;
        ps2RadioWheelSetAvailable(!valid || lcsVehicleHasRadio(rdram, vehicle));
        const uint32_t station = valid ? rdram[vehicle + kLcsRadioField] : 0xFFu;
        const uint32_t previous = g_lcsRadioStation.exchange(station, std::memory_order_relaxed);
        // Always on, few and short: the owner heard the radio stop and the log
        // had no trace of it.
        static uint32_t s_radioLines = 0;
        if (station != previous && (s_trace || s_radioLines < 200u))
        {
            ++s_radioLines;
            char line[80];
            std::snprintf(line, sizeof(line), "[radio] station=%u%s at %.1f s\n", station,
                          ps2MusicStationRadioOff() ? " (radio off)" : "", GetTime());
            std::cerr << line << std::flush;
        }
        {
            // The game's music manager (0x408870). A change of track: +0x352 is
            // 1 until the stream plays, +0x355 once it was asked for, +0x353 the
            // wanted track, +0x34E the playing one (0x43: none); +0x6 the fade.
            constexpr uint32_t kMusic = 0x00408870u, kStreamVolumes = 0x003DF584u;
            const uint8_t *music = rdram + kMusic;
            const auto report = [&](const char *what, uint32_t frames)
            {
                char line[320];
                std::snprintf(line, sizeof(line),
                              "[radio] %s %u: at %.1f s vehicle %02x voices %06x next %02x playing %02x changing %u want %02x asked %u car %u script %u "
                              "announce %02x/%u/%u fade %u %u %u step %u volumes %u %u %u %u",
                              what, frames, GetTime(), station,
                              g_ps2AudibleVoices[1].load(std::memory_order_relaxed), music[0x34D], music[0x34E], music[0x352], music[0x353], music[0x355],
                              music[0x356], music[0x344], music[0x8], music[0x9], music[0xB], music[0x5], music[0x6],
                              music[0x7], rdram[0x003D0790u], rdram[kStreamVolumes], rdram[kStreamVolumes + 1u],
                              rdram[kStreamVolumes + 2u], rdram[kStreamVolumes + 3u]);
                std::cerr << line << std::endl;
            };
            // Always on, for a fault the owner heard three times and no test
            // shows: the player sits in a vehicle tuned to a station, and for 5
            // seconds another track plays or the stream's two voices (22 and 23
            // of the second core) cannot be heard, whatever the game believes.
            static uint32_t s_silent = 0, s_reports = 0;
            // (Police cars and the like have a track of their own, 10 or more.)
            constexpr uint32_t kStreamVoices = 0xC00000u;
            const bool silent = valid && station < kLcsSilentSlot && rdram[kLcsPauseMenuOpen] == 0u &&
                                !ps2MusicStationRadioOff() &&
                                (music[0x34E] != station ||
                                 (g_ps2AudibleVoices[1].load(std::memory_order_relaxed) & kStreamVoices) != kStreamVoices);
            if (silent)
            {
                if (++s_silent == 300u && s_reports < 20u)
                {
                    ++s_reports;
                    report("silent, frames", s_silent);
                }
            }
            else
            {
                if (s_silent >= 300u)
                    report("no longer silent, frames", s_silent);
                s_silent = 0;
            }
            // The game thinks a station plays, but its stream reads nothing any
            // more (it reads 256 KB every few seconds).
            {
                static uint64_t s_reads = 0;
                static double s_readAt = 0.0;
                static bool s_starved = false;
                const uint64_t reads = g_ps2IopFileReads.load(std::memory_order_relaxed);
                const double now = GetTime();
                const bool tuned = music[0x356] != 0u && music[0x34E] < kLcsSilentSlot;
                if (reads != s_reads || !tuned)
                {
                    if (s_starved)
                        report("stream reads again, seconds", static_cast<uint32_t>(now - s_readAt));
                    s_starved = false;
                    s_reads = reads;
                    s_readAt = now;
                }
                else if (!s_starved && now - s_readAt > 30.0 && s_reports < 20u)
                {
                    s_starved = true;
                    ++s_reports;
                    report("stream reads nothing, seconds", static_cast<uint32_t>(now - s_readAt));
                }
            }
            static uint32_t s_changes = 0; // a session's first ones, for the way into the fault
            if (s_trace || s_changes < 300u)
            {
                static uint32_t s_frames = 0;
                static std::array<uint8_t, 8> s_seen{};
                const std::array<uint8_t, 8> now = {music[0x34D], music[0x34E], music[0x352], music[0x353],
                                                    music[0x355], music[0x356], music[0x9],   music[0x6] != 0u};
                ++s_frames;
                if (std::exchange(s_seen, now) != now)
                {
                    ++s_changes;
                    report("frame", s_frames);
                }
            }
        }
        // Radio Off: re-tune the car to the silent slot once per switch-off
        // (and again in a different car). From then on the state, not a
        // station *change*, decides: leaving the silent slot is a retune by
        // the player, so the radio is back on. Deciding on changes missed a
        // retune when the vehicle lookup blinked for a frame, left the switch
        // off, and the next "off" hold turned it on - playing Custom.
        static bool s_pushed = false;
        static uint32_t s_pushedVehicle = 0u;
        if (!ps2MusicStationRadioOff() || (valid && vehicle != s_pushedVehicle))
            s_pushed = false;
        // The re-tune goes through the game's own L1 path (see
        // lcsNextStationPressed): the pending step word at 0x3D0790 plus one
        // faked L1 press. Writing the vehicle's station byte
        // directly changes the number but not what plays - the station kept
        // playing (it only looked right from Custom, which is silent anyway).
        // The handler adds its own one step for the press, so the step is
        // corrected by a learned extra and re-tried (closed loop) until the car
        // sits on the silent slot.
        constexpr uint32_t kLcsPendingStationStep = 0x003D0790u;
        static int s_pushWait = 0, s_pushTries = 0;
        static uint32_t s_extra = 1u, s_stationBefore = 0xFFu;
        if (!ps2MusicStationRadioOff())
            s_pushWait = s_pushTries = 0;
        if (ps2MusicStationRadioOff() && valid)
        {
            if (!s_pushed)
            {
                bool done = station == kLcsSilentSlot;
                const bool canStep = g_lcsOrigNextStationPressed != nullptr && station <= kLcsSilentSlot;
                if (!done && s_pushWait > 0 && station != s_stationBefore)
                {
                    // Applied, but off target: learn the handler's extra step.
                    s_extra = (s_extra + station + 11u - kLcsSilentSlot) % 11u;
                    s_pushWait = 0;
                }
                if (!done && s_pushWait == 0 && canStep && s_pushTries < 3)
                {
                    const uint32_t step = (kLcsSilentSlot + 22u - station - s_extra) % 11u;
                    std::memcpy(rdram + kLcsPendingStationStep, &step, sizeof(step));
                    g_lcsForceNextStation.store(true, std::memory_order_relaxed); // + the game's own 1
                    s_stationBefore = station;
                    s_pushWait = 90; // frames for the game to apply it
                    ++s_pushTries;
                    if (s_trace)
                        std::cerr << "[radio] off: stepping " << station << " +" << step << " (+" << s_extra
                                  << " by the game) to the silent slot" << std::endl;
                }
                else if (!done && (s_pushWait == 0 || --s_pushWait == 0))
                {
                    rdram[vehicle + kLcsRadioField] = kLcsSilentSlot; // fallback
                    done = true;
                    if (s_trace)
                        std::cerr << "[radio] off: step not applied, wrote the slot directly" << std::endl;
                }
                if (done)
                {
                    g_lcsRadioStation.store(kLcsSilentSlot, std::memory_order_relaxed);
                    s_pushed = true;
                    s_pushWait = s_pushTries = 0;
                    s_pushedVehicle = vehicle;
                    if (s_trace)
                        std::cerr << "[radio] off: on the silent slot" << std::endl;
                }
            }
            else if (station != kLcsSilentSlot)
            {
                ps2MusicStationSetRadioOff(false);
                s_pushed = false;
                if (s_trace)
                    std::cerr << "[radio] retuned to " << station << " -> radio on" << std::endl;
            }
        }
        radioWheelTimeScale(rdram, 0x003D9CE4u);
    // Radio wheel: a station picked on the wheel is tuned the same way as
        // Radio Off above - the pending step plus one faked L1, in the game's
        // own path (audio and pop-up), with the handler's extra step learned
        // and the step re-tried until the car is on the chosen station.
        {
            static int s_target = -1, s_wait = 0, s_tries = 0;
            static uint32_t s_wheelExtra = 1u, s_before = 0xFFu;
            const int choice = ps2RadioWheelTakeChoice();
            if (choice == kRadioWheelOff)
            {
                ps2MusicStationSetRadioOff(true); // re-tuned to the silent slot above
                s_target = -1;
            }
            else if (choice >= 0)
            {
                if (ps2MusicStationRadioOff())
                    ps2MusicStationSetRadioOff(false);
                s_target = choice == kRadioWheelCustom ? static_cast<int>(kLcsSilentSlot) : choice;
                s_wait = s_tries = 0;
            }
            if (s_target >= 0 && valid && station <= kLcsSilentSlot)
            {
                const uint32_t target = static_cast<uint32_t>(s_target);
                if (station == target)
                    s_target = -1;
                else
                {
                    if (s_wait > 0 && station != s_before)
                    {
                        s_wheelExtra = (s_wheelExtra + station + 11u - target) % 11u;
                        s_wait = 0;
                    }
                    if (s_wait == 0 && s_tries < 4 && g_lcsOrigNextStationPressed != nullptr)
                    {
                        const uint32_t step = (target + 22u - station - s_wheelExtra) % 11u;
                        std::memcpy(rdram + kLcsPendingStationStep, &step, sizeof(step));
                        g_lcsForceNextStation.store(true, std::memory_order_relaxed);
                        s_before = station;
                        s_wait = 90;
                        ++s_tries;
                        if (s_trace)
                            std::cerr << "[radio] wheel: " << station << " -> " << target << " step " << step << std::endl;
                    }
                    else if (s_wait > 0)
                        --s_wait;
                    else
                        s_target = -1; // gave up
                }
            }
        }
        if (const uint32_t name = lcsRadioOffNameAddr(rdram))
        {
            static const uint16_t kCustom[10] = {'C', 'u', 's', 't', 'o', 'm', 0, 0, 0, 0};
            static const uint16_t kOff[10] = {'R', 'a', 'd', 'i', 'o', ' ', 'O', 'f', 'f', 0};
            const uint16_t *want = (ps2MusicStationRadioOff() || !ps2HostSettings().musicStation) ? kOff : kCustom;
            if (std::memcmp(rdram + name, want, sizeof(kCustom)) != 0)
                std::memcpy(rdram + name, want, sizeof(kCustom));
        }
    }

    PS2Runtime::RecompiledFunction g_lcsOrigSetFarClip = nullptr;

    float lcsDrawDistanceSetting()
    {
        return storiesDrawDistance();
    }

    // PS2X_LCS_VIS_TRACE=1: per 60 scene frames, what the scan decided: objects
    // drawn, and objects in range whose model is not loaded, by distance.
    struct LcsVisTrace
    {
        uint32_t frames = 0, visible = 0, missing[5] = {}, full = 0, farthest = 0;
        float nearestMissing = 1e9f;
        uint32_t nearestModel = 0;
    } g_lcsVis;

    void lcsEntityVisibility(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t entity = getRegU32(ctx, 4) & PS2_RAM_MASK, ra = getRegU32(ctx, 31);
        if (rangeListsFull(rdram, ctx))
        {
            ++g_lcsVis.full;
            return;
        }
        g_range.origEntityVisibility(rdram, ctx, runtime);
        static const bool s_trace = std::getenv("PS2X_LCS_VIS_TRACE") != nullptr;
        if (!s_trace || ctx->pc != ra || entity + 0x60u > PS2_RAM_SIZE)
            return;
        float pos[3], camera[3];
        std::memcpy(pos, rdram + entity + 0x30u, sizeof(pos));
        std::memcpy(camera, rdram + 0x0060CF50u, sizeof(camera));
        const float dist = std::hypot(pos[0] - camera[0], pos[1] - camera[1], pos[2] - camera[2]);
        const uint32_t result = getRegU32(ctx, 2);
        if (result == 1u)
        {
            ++g_lcsVis.visible;
            if (dist < 1e5f)
                g_lcsVis.farthest = std::max(g_lcsVis.farthest, static_cast<uint32_t>(dist));
        }
        else if (result == 3u)
        {
            ++g_lcsVis.missing[dist < 50.0f ? 0 : dist < 100.0f ? 1 : dist < 200.0f ? 2 : dist < 330.0f ? 3 : 4];
            if (dist < g_lcsVis.nearestMissing)
            {
                g_lcsVis.nearestMissing = dist;
                uint16_t model = 0;
                std::memcpy(&model, rdram + entity + 0x58u, 2);
                g_lcsVis.nearestModel = model;
            }
        }
    }

    void lcsVisTraceFrame(PS2Runtime *runtime)
    {
        static const bool s_trace = std::getenv("PS2X_LCS_VIS_TRACE") != nullptr;
        if (!s_trace || ++g_lcsVis.frames < 60u)
            return;
        const LcsVisTrace &t = g_lcsVis;
        std::fprintf(stderr,
                     "[lcs:vis] vsync=%llu per frame: visible=%.0f farthest=%u not-loaded <50:%.1f <100:%.1f <200:%.1f <330:%.1f "
                     "far:%.1f nearest=%.0f model=%u full=%u\n",
                     static_cast<unsigned long long>(runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed)),
                     t.visible / 60.0, t.farthest, t.missing[0] / 60.0, t.missing[1] / 60.0, t.missing[2] / 60.0,
                     t.missing[3] / 60.0, t.missing[4] / 60.0, t.nearestMissing < 1e8f ? t.nearestMissing : -1.0f,
                     t.nearestModel, t.full);
        g_lcsVis = {};
    }

    // Perf recording (PS2X_PERF_LOG or F2 > Debug): each game frame that took
    // 3+ VBlanks or over 50 ms, with the game thread's own CPU time in it -
    // near the wall time = the game thread was busy (its work), far below =
    // it waited (GPU queue, disc, a lock). Once per frame from the scene
    // camera hook (game thread).
    void lcsFrameTiming(PS2Runtime *runtime)
    {
        const char *path = ps2PerfLogPath();
        static uint64_t s_lastTick = 0;
        static double s_lastWall = 0.0, s_lastCpu = 0.0;
        static uint64_t s_frames = 0, s_slow = 0;
        const double cpuNow = ps2ThreadCpuSeconds();
        const double wallNow = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const uint64_t tick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
        static uint64_t s_hist[6] = {};
        if (path != nullptr && s_lastTick != 0u)
            ++s_hist[std::min<uint64_t>(tick - s_lastTick, 5u)];
        if (path != nullptr && s_frames % 600u == 599u)
            if (FILE *f = std::fopen(path, "a"))
            {
                std::fprintf(f, "[frame] gaps 0:%llu 1:%llu 2:%llu 3:%llu 4:%llu 5+:%llu\n",
                             (unsigned long long)s_hist[0], (unsigned long long)s_hist[1], (unsigned long long)s_hist[2],
                             (unsigned long long)s_hist[3], (unsigned long long)s_hist[4], (unsigned long long)s_hist[5]);
                std::fclose(f);
            }
        if (path != nullptr && s_lastTick != 0u)
        {
            ++s_frames;
            const uint64_t vblanks = tick - s_lastTick;
            const double wallMs = (wallNow - s_lastWall) * 1000.0, cpuMs = (cpuNow - s_lastCpu) * 1000.0;
            if (vblanks >= 3u || wallMs > 50.0)
            {
                ++s_slow;
                if (FILE *f = std::fopen(path, "a"))
                {
                    std::fprintf(f, "[frame] tick=%llu vblanks=%llu wallMs=%.1f cpuMs=%.1f %s slow=%llu/%llu\n",
                                 static_cast<unsigned long long>(tick), static_cast<unsigned long long>(vblanks), wallMs,
                                 cpuMs, cpuMs > wallMs * 0.8 ? "busy" : "waited", static_cast<unsigned long long>(s_slow),
                                 static_cast<unsigned long long>(s_frames));
                    std::fclose(f);
                }
            }
        }
        s_lastTick = tick;
        s_lastWall = wallNow;
        s_lastCpu = cpuNow;
    }

    // The game's Widescreen option follows the port's aspect setting, as on VCS
    // (vcsApplyWidescreen). It is one byte, 0x3D8B8A (0 = 4:3, 1 = 16:9), which
    // the display menu's toggle (0x342DD8) flips and nothing else: the camera's
    // aspect, the 2D scale (0x320B58) and the HUD layout read it live. This is
    // the function that picks the frame's aspect (1.33333 / 1.77778) from it at
    // the start of every frame, in play, menus and loading alike, so the byte is
    // set just before it is read. The save and the settings load also write it.
    PS2Runtime::RecompiledFunction g_lcsOrigFrameAspect = nullptr;

    void lcsFrameAspect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kWidescreen = 0x003D8B8Au;
        const uint8_t value = ps2HostSettings().aspect == PS2HostSettings::Aspect::Widescreen ? 1u : 0u;
        if (rdram[kWidescreen] != value)
        {
            if (std::getenv("PS2X_WIDESCREEN_LOG") != nullptr)
                std::cerr << "[ws] game option " << unsigned(rdram[kWidescreen]) << " -> " << unsigned(value) << std::endl;
            rdram[kWidescreen] = value;
        }
        g_lcsOrigFrameAspect(rdram, ctx, runtime);
    }

    void lcsSetFarClip(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (getRegU32(ctx, 31) == 0x001F5DE0u) // the scene camera, once per frame
        {
            lcsFrameTiming(runtime);
            lcsVisTraceFrame(runtime);
            // PS2X_FREEZE_TEST=<seconds>: stall the game thread once, ~20 s into
            // play, to test the freeze watchdog's log (ps2_log_capture.cpp).
            if (static const char *s_freeze = std::getenv("PS2X_FREEZE_TEST"); s_freeze != nullptr)
            {
                static int s_frames = 0;
                if (++s_frames == 600)
                {
                    std::cerr << "[debug] PS2X_FREEZE_TEST: stalling the game thread for " << std::atoi(s_freeze) << " s"
                              << std::endl;
                    std::this_thread::sleep_for(std::chrono::seconds(std::atoi(s_freeze)));
                }
            }
            const float scale = lcsDrawDistanceSetting();
            const float gameFar = ctx->f[12];
            if (scale != 1.0f && std::isfinite(ctx->f[12]) && ctx->f[12] > 0.0f)
                ctx->f[12] *= scale;
            g_storiesGameFar = gameFar;
            g_storiesAppliedFar = ctx->f[12];
            // Detail distance: CCamera::Process rewrote LODDistMultiplier
            // (TheCamera 0x43BBF0 + 0x170) earlier this frame; the scene is
            // built after this point, so scaling the fresh value here never
            // compounds.
            constexpr uint32_t kLodMultiplier = 0x0043BBF0u + 0x170u;
            float lod = 0.0f;
            std::memcpy(&lod, rdram + kLodMultiplier, sizeof(lod));
            const float kept = wideKeepLod(lod) * scale;
            if (kept != lod && lod != g_wideView.lodWritten && std::isfinite(lod) && lod > 0.0f && lod < 100.0f)
            {
                std::memcpy(rdram + kLodMultiplier, &kept, sizeof(kept));
                g_wideView.lodWritten = kept;
            }
            storiesScaleGeneration(rdram, 0x0043BBF0u + 0x174u);
            lcsRadioFrame(rdram);
            lcsHelpWidths(rdram);
            storiesHelpButtonsFrame(rdram, &lcsHelpPicture);
            lcsWeaponWheelFrame(rdram, runtime);
            lcsAutosaveFrame(rdram, ctx, runtime);
        }
        g_lcsOrigSetFarClip(rdram, ctx, runtime);
        if (getRegU32(ctx, 31) == 0x001F5DE0u)
        {
            if (!g_lcsRetryModelRequests.empty())
            {
                const uint32_t model = g_lcsRetryModelRequests.back();
                g_lcsRetryModelRequests.pop_back();
                if (const auto request = runtime->lookupFunction(g_lcsRetryRequestTail))
                {
                    SET_GPR_U32(ctx, 4, model);
                    SET_GPR_U32(ctx, 5, 1u);
                    ctx->pc = g_lcsRetryRequestTail;
                    request(rdram, ctx, runtime);
                    return;
                }
            }
            if (const uint32_t load = std::exchange(g_lcsRetryLoadTail, 0u); load != 0u)
            {
                if (const auto loader = runtime->lookupFunction(load))
                {
                    // Yield through the guest scheduler during disc I/O.
                    // The loader returns directly to the SetFarClip caller.
                    SET_GPR_U32(ctx, 4, 0u);
                    ctx->pc = load;
                    std::cerr << "[retry] loading requested weapon models on the guest thread" << std::endl;
                    loader(rdram, ctx, runtime);
                    return;
                }
            }
            lcsAutosaveTail(rdram, ctx, runtime);
        }
    }

    void applyGtaLcsUs(PS2Runtime &runtime)
    {
        ps2AchievementsSetValues(&lcsAchievementValue);
        // The runtime's defaults are VCS's. LCS's movie player keeps one queued
        // audio packet ahead (its logo and cutscene audio was tuned to that).
        ps2_stubs::setMpegAudioThrottle(1u);
        ps2_stubs::setMpegClearScreenAfterMovie(448u);
        ps2PromptArtSetTables(&kLcsPromptTables);
        g_lcsCamera = true; // the camera reader above; see lcsReadCamera
        runtime.setVu0MissHook(0x0026F014u, &lcsSkipMissedTriangles);
        g_gsStoriesPostPasses.store(true, std::memory_order_relaxed);
        g_ps2DiscSpeed.store(100u, std::memory_order_relaxed); // districts load in one go, with the game stopped
        runtime.padBackend().setVehicleProbe(&ps2_game_overrides::detail::lcsPlayerInVehicle,
                                            runtime.memory().getRDRAM());
        // "In a menu": the pause menu (which is also LCS's start menu), or no
        // player yet (title / loading) - the menu keys, not the gameplay keys.
        runtime.padBackend().setMenuProbe([](const uint8_t *rdram)
                                          { return rdram[kLcsPauseMenuOpen] != 0u || vcsRead32(rdram, 0x00408E40u) == 0u; },
                                          runtime.memory().getRDRAM());
        runtime.padBackend().setCutsceneProbe([](const uint8_t *rdram)
                                              { return vcsRead32(rdram, kLcsCutsceneRunning) != 0u; },
                                              runtime.memory().getRDRAM());
        // Mouse look: the follow-ped camera mode.
        if ((g_lcsOrigFollowPed = runtime.lookupFunction(0x00281E90u)))
            runtime.replaceFunction(0x00281E90u, &lcsFollowPed);
        // Mouse look in vehicles: the vehicle camera mode and the step after the
        // camera update.
        if ((g_lcsOrigFollowCar = runtime.lookupFunction(0x00283EB8u)))
            runtime.replaceFunction(0x00283EB8u, &lcsFollowCar);
        if ((g_lcsOrigAfterCamProcess = runtime.lookupFunction(0x00287020u)))
            runtime.replaceFunction(0x00287020u, &lcsAfterCamProcess);
        // Custom Soundtracks: the music folder plays on the silent slot while in
        // a vehicle, the runtime radio is on, the pause menu is closed and no
        // cutscene runs (see lcsRadioFrame).
        ps2MusicStationSetQuery([](const uint8_t *rdram)
                                {
                                    uint32_t cutscene = 0;
                                    std::memcpy(&cutscene, rdram + kLcsCutsceneRunning, 4);
                                    const uint32_t vehicle = lcsPlayerVehicle(rdram);
                                    // The "mission passed" tune (track 0x40 outside the radio): the game
                                    // stops its stations for it.
                                    if (rdram[0x00408870u + 0x34Fu] == 0u && rdram[0x00408870u + 0x34Du] == 0x40u)
                                        return false;
                                    return g_lcsRadioStation.load(std::memory_order_relaxed) == kLcsSilentSlot && vehicle != 0u &&
                                           lcsVehicleHasRadio(rdram, vehicle) && rdram[kLcsPauseMenuOpen] == 0u &&
                                           cutscene == 0u;
                                });
        // Free aim: shots at ProcessLineOfSight; "aimable gun on foot" for the pad.
        if ((g_lcsOrigLineOfSight = runtime.lookupFunction(kLcsLineOfSight)))
            runtime.replaceFunction(kLcsLineOfSight, &lcsLineOfSightHook);
        runtime.padBackend().setFreeAimProbe(&lcsFreeAimWeapon, runtime.memory().getRDRAM());
        g_lcsReapplyMoveAnims = runtime.lookupFunction(0x00348060u);
        for (const auto &[address, original, hook] :
             std::initializer_list<std::tuple<uint32_t, PS2Runtime::RecompiledFunction *, PS2Runtime::RecompiledFunction>>{
                 {0x00171F20u, &g_lcsOrigTargetHeld, &lcsTargetHeld},
                 {0x001727A8u, &g_lcsOrigFreeAimTap, &lcsFreeAimTap},
                 {0x002930F0u, &g_lcsOrigWeaponCamera, &lcsWeaponCamera},
                 {0x0034A4A0u, &g_lcsOrigMoveAimEntity, &lcsMoveAimEntity},
                 {0x002B6250u, &g_lcsOrigAimMarks, &lcsAimMarks},
                 {0x0034CD68u, &g_lcsOrigAimRoots, &lcsAimRoots},
                 {0x00286F88u, &g_lcsOrigMouseCamera, &lcsMouseCamera},
                 {0x0034BE08u, &g_lcsOrigChangeWeapon, &lcsChangeWeapon},
                 {0x0034C518u, &g_lcsOrigMoveGroup, &lcsMoveGroup},
                 {0x003330D8u, &g_lcsOrigTurnBone, &lcsTurnBone},
                 {0x001D5D58u, &g_lcsOrigWalkWay, &lcsWalkWay},
                 {0x001D5830u, &g_lcsOrigWalkStep, &lcsWalkStep},
                 {0x00146458u, &g_lcsOrigFindAnim, &lcsFindAnim},
                 {0x0034CC88u, &g_lcsOrigFaceTarget, &lcsFaceTarget},
                 {0x0013FA48u, &g_lcsOrigUpdateAnims, &lcsUpdateAnims},
                 {0x00270730u, &g_lcsOrigPointGun, &lcsPointGun}})
            if ((*original = runtime.lookupFunction(address)))
                runtime.replaceFunction(address, hook);
        if ((g_lcsOrigRunScripts = runtime.lookupFunction(0x0010A288u)))
            runtime.replaceFunction(0x0010A288u, &lcsRunScripts);
        if ((g_lcsOrigCollect = runtime.lookupFunction(0x001094C8u)))
            runtime.replaceFunction(0x001094C8u, &lcsCollect);
        if ((g_lcsOrigInArea = runtime.lookupFunction(0x002D3708u)))
            runtime.replaceFunction(0x002D3708u, &lcsInArea);
        if ((g_lcsOrigSetMusicVolume = runtime.lookupFunction(0x00114D68u)))
            runtime.replaceFunction(0x00114D68u, &lcsSetMusicVolume);
        if ((g_lcsOrigNextStationPressed = runtime.lookupFunction(0x00171D28u)))
            runtime.replaceFunction(0x00171D28u, &lcsNextStationPressed);
        // Radio wheel: the stations in the game's order (GXT FEA_FM0..9);
        // the silent slot is Custom Soundtracks, or Radio Off while the
        // runtime radio is switched off.
        {
            static const char *const kStations[] = {"Head Radio", "Double Clef FM", "K-Jah",        "Rise FM",
                                                    "Lips 106",   "Radio Del Mundo", "MSX 98",      "Flashback FM",
                                                    "The Liberty Jam", "LCFR"};
            Ps2RadioWheelGame wheel;
            wheel.stations = kStations;
            wheel.count = 10;
            wheel.tint[0] = 120; // LCS: the GTA III Definitive Edition's olive (darkened) behind the wheel
            wheel.tint[1] = 110;
            wheel.tint[2] = 62;
            wheel.accent[0] = 219; // LCS red, as its GPS line
            wheel.accent[1] = 36;
            wheel.accent[2] = 38;
            wheel.current = []()
            {
                const uint32_t station = g_lcsRadioStation.load(std::memory_order_relaxed);
                if (station == kLcsSilentSlot)
                    return ps2MusicStationRadioOff() ? kRadioWheelOff : kRadioWheelCustom;
                return station < kLcsSilentSlot ? static_cast<int>(station) : -1;
            };
            wheel.iconKey = "lcs";
            // Cheats (F2 > Cheats, or typed): the PS2 combos (Grand Theft Wiki,
            // Cheats_in_GTA_Liberty_City_Stories, PS2 table), words from the
            // PC GTA III where one fits.
            static const Ps2Cheat kLcsCheats[] = {
                {"Weapon set 1", "GUNSGUNSGUNS", "up,square,square,down,left,square,square,right"},
                {"Weapon set 2", "PROFESSIONALTOOLS", "up,circle,circle,down,left,circle,circle,right"},
                {"Weapon set 3", "NUTTERTOOLS", "up,cross,cross,down,left,cross,cross,right"},
                {"Full health", "GESUNDHEIT", "l1,r1,cross,l1,r1,square,l1,r1"},
                {"Full armour", "TORTOISE", "l1,r1,circle,l1,r1,cross,l1,r1"},
                {"$250,000", "IFIWEREARICHMAN", "l1,r1,triangle,l1,r1,circle,l1,r1"},
                {"Never wanted", "NOPOLICEPLEASE", "l1,l1,triangle,r1,r1,cross,square,circle"},
                {"Raise wanted level (2 stars)", "MOREPOLICEPLEASE", "l1,r1,square,l1,r1,triangle,l1,r1"},
                {"Sunny weather", "SKINCANCERFORME", "l1,l1,circle,r1,r1,square,triangle,cross"},
                {"Clear weather", "APLEASANTDAY", "up,down,circle,up,down,square,l1,r1"},
                {"Overcast weather", "ILIKESCOTLAND", "up,down,cross,up,down,triangle,l1,r1"},
                {"Rainy weather", "ILOVESCOTLAND", "up,down,square,up,down,circle,l1,r1"},
                {"Foggy weather", "PEASOUP", "up,down,triangle,up,down,cross,l1,r1"},
                {"Faster clock", "TIMEFLIESWHENYOU", "l1,l1,left,l1,l1,right,circle,cross"},
                {"Faster gameplay", "ONSPEED", "r1,r1,l1,r1,r1,l1,down,cross"},
                {"Slower gameplay", "BOOOOOORING", "r1,triangle,cross,r1,square,circle,left,right"},
                {"Spawn Rhino tank", "GIVEUSATANK", "l1,l1,left,l1,l1,right,triangle,circle"},
                {"Spawn Trashmaster", "RUBBISHCAR", "triangle,circle,down,triangle,circle,up,l1,l1"},
                {"Destroy all cars", "BANGBANGBANG", "l1,l1,left,l1,l1,right,cross,square"},
                {"Perfect traction", "CORNERSLIKEMAD", "l1,up,left,r1,triangle,circle,down,cross"},
                {"Cars drive on water", "SEAWAYS", "circle,cross,down,circle,cross,up,l1,l1"},
                {"All vehicles chrome plated", "CHROMEPLATED", "triangle,r1,l1,down,down,r1,r1,triangle"},
                {"Black cars", "IWANTITPAINTEDBLACK", "circle,circle,r1,triangle,triangle,l1,square,square"},
                {"White cars", "WHITECARS", "cross,cross,r1,circle,circle,l1,triangle,triangle"},
                {"Bike tyre size", "BIGWHEELS", "circle,right,cross,up,right,cross,l1,square"},
                {"Aggressive drivers", "MADDRIVERS", "square,square,r1,cross,cross,l1,circle,circle"},
                {"All green lights", "GREENLIGHT", "triangle,triangle,r1,square,square,l1,cross,cross"},
                {"Big heads", "BIGHEADS", "down,down,down,circle,circle,cross,l1,r1"},
                {"People follow you", "FANNYMAGNET", "down,down,down,triangle,triangle,circle,l1,r1"},
                {"Pedestrian gets in your vehicle", "HOPIN", "cross,square,down,cross,square,up,r1,r1"},
                {"Pedestrians have weapons", "WEAPONSFORALL", "r1,r1,l1,r1,r1,l1,right,circle"},
                {"Pedestrians riot", "ITSALLGOINGWRONG", "l1,l1,r1,l1,l1,r1,left,square"},
                {"Pedestrians attack you", "NOBODYLIKESME", "l1,l1,r1,l1,l1,r1,up,triangle"},
                {"Media attention", "MEDIAATTENTION", "l1,up,right,r1,triangle,square,down,cross"},
                {"Commit suicide", "ICANTTAKEITANYMORE", "l1,down,left,r1,cross,circle,up,triangle"},
                {"Game credits", "CREDITS", "l1,r1,l1,r1,up,down,l1,r1"},
            };
            storiesInstallCheats<0x00170A10u, 0x0016F030u, 0x91u>(runtime);
            storiesInstallScope<kLcsScope>(runtime);
            retryWatchTexts(runtime, 0x00332E68u);
            ps2CheatsRegister(kLcsCheats, static_cast<int>(sizeof(kLcsCheats) / sizeof(kLcsCheats[0])));
            ps2RadioWheelRegister(wheel);
            ps2_stubs::setMemoryCardWriteGuard(&lcsCardWriteGuard);
            ps2SetMapMouseHook(&lcsMapMouseHook, &lcsMenuWantsCapture);
            ps2SetMapOpenProbe(&lcsMapOpen);
            // Weapon wheel: dark segments in the wheel's tint, icons in one
            // colour: the DE's tan (owner choice).
            {
                Ps2WeaponWheelGame weapons;
                weapons.read = &lcsWeaponSlots;
                weapons.name = &lcsWeaponName;
                weapons.showsAmmo = &lcsWeaponShowsAmmo;
                weapons.iconColour = 0xD8B278;
                weapons.iconHighlight = 0xF2DDB0;
                weapons.twoTone = false;
                ps2WeaponWheelRegister(weapons);
                const std::filesystem::path img = PS2Runtime::getIoPaths().cdRoot / "MODELS" / "GTA3PS2.IMG";
                std::thread([img]()
                            {
                                std::vector<std::string> names;
                                for (const char *n : kLcsWeaponIcons)
                                    if (*n)
                                        names.push_back(n);
                                const auto start = std::chrono::steady_clock::now();
                                auto icons = ps2StoriesReadArchiveTextures(img, names, Ps2StoriesLayout::Lcs);
                                for (auto &t : ps2StoriesReadTextures(PS2Runtime::getIoPaths().cdRoot / "CHK" / "PS2" / "GAME.DTZ",
                                                                      {"fist"}, Ps2StoriesLayout::Lcs))
                                    icons.push_back(std::move(t));
                                const std::filesystem::path own = ps2ExecutableDirectory() / "weapon_icons";
                                const std::filesystem::path mine = ps2WeaponWheelPlayerIconFolder();
                                int ownCount = 0, mineCount = 0;
                                auto loadPng = [](const std::filesystem::path &path, int type, Ps2WeaponIconSource source)
                                {
                                    std::error_code ec;
                                    if (!std::filesystem::exists(path, ec))
                                        return false;
                                    Image image = LoadImage(path.string().c_str());
                                    if (image.data == nullptr)
                                        return false;
                                    ImageFormat(&image, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
                                    ps2WeaponWheelSetIcon(type, image.width, image.height,
                                                          static_cast<const uint8_t *>(image.data), source);
                                    UnloadImage(image);
                                    return true;
                                };
                                std::string missing;
                                for (int type = 0; type < static_cast<int>(sizeof(kLcsWeaponIcons) / sizeof(kLcsWeaponIcons[0])); ++type)
                                {
                                    bool found = false;
                                    for (const auto &t : icons)
                                        if (*kLcsWeaponIcons[type] && t.name == kLcsWeaponIcons[type])
                                        {
                                            // PS2X_WEAPON_ICON_DUMP=<dir> (art reference): each icon as <Name>.png.
                                            if (const char *dump = std::getenv("PS2X_WEAPON_ICON_DUMP"))
                                            {
                                                std::string file = lcsWeaponName(type);
                                                std::replace(file.begin(), file.end(), ' ', '_');
                                                Image image{const_cast<uint8_t *>(t.rgba.data()), t.width, t.height, 1,
                                                            PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                                                ExportImage(image, (std::string(dump) + "/" + file + ".png").c_str());
                                            }
                                            ps2WeaponWheelSetIcon(type, t.width, t.height, t.rgba.data());
                                            ps2WeaponWheelSetIconModKey(type, t.clutHash, t.gsBits);
                                            found = true;
                                            break;
                                        }
                                    std::string file = lcsWeaponName(type);
                                    std::replace(file.begin(), file.end(), ' ', '_');
                                    ownCount += loadPng(own / (file + ".png"), type, Ps2WeaponIconSource::Port);
                                    mineCount += loadPng(mine / (file + ".png"), type, Ps2WeaponIconSource::Player);
                                    if (!found && *kLcsWeaponIcons[type])
                                        missing += std::string(" ") + kLcsWeaponIcons[type];
                                }
                                std::cerr << "[weapon wheel] " << icons.size() << " of " << names.size()
                                          << " weapon icons read from " << img.string() << " in "
                                          << std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now() - start)
                                                 .count()
                                          << " ms; missing:" << missing << "; " << ownCount << " modern, " << mineCount
                                          << " of the player's own" << std::endl;
                            })
                    .detach();
            }
            // Its logos: the LCS frontend dictionary in PS2/GAME.DTZ names
            // them after the stations (the Audio page shows them).
            storiesLoadWheelIcons({"head", "doubleclef", "kjah", "rise", "lips106", "radiodelmundo", "msx",
                                   "flashback", "libertyjam", "libertyfree"},
                                  Ps2StoriesLayout::Lcs, std::filesystem::path("CHK") / "PS2" / "GAME.DTZ");
            // The station name in the radio pop-up's font: "font2" in the
            // fonts dictionary, an ASCII grid from the space (16 x 20 px cells,
            // 16 per row). Each glyph is its cell trimmed to the ink, with the
            // pop-up's wide letter spacing; lower case shows as capitals, as
            // the pop-up does.
            std::thread([]()
                        {
                            const std::filesystem::path dtz =
                                PS2Runtime::getIoPaths().cdRoot / "CHK" / "PS2" / "GAME.DTZ";
                            const auto fonts = ps2StoriesReadTextures(dtz, {"font2"}, Ps2StoriesLayout::Lcs);
                            if (fonts.empty() || fonts[0].width < 256 || fonts[0].height < 120)
                            {
                                std::cerr << "[radio wheel] name font not found" << std::endl;
                                return;
                            }
                            const auto &sheet = fonts[0];
                            static std::vector<Ps2RadioWheelGlyph> s_glyphs;
                            for (int c = 33; c < 127; ++c)
                            {
                                const int cell = (c >= 'a' && c <= 'z' ? c - 32 : c) - 32;
                                const int cx = (cell % 16) * 16, cy = (cell / 16) * 20;
                                int lo = 16, hi = -1;
                                for (int y = 0; y < 20 && cy + y < sheet.height; ++y)
                                    for (int x = 0; x < 16; ++x)
                                        if (sheet.rgba[(static_cast<size_t>(cy + y) * sheet.width + cx + x) * 4u + 3u] > 30)
                                        {
                                            lo = std::min(lo, x);
                                            hi = std::max(hi, x);
                                        }
                                if (hi < lo)
                                    continue;
                                s_glyphs.push_back(Ps2RadioWheelGlyph{static_cast<char>(c), static_cast<uint16_t>(cx + lo),
                                                                      static_cast<uint16_t>(cy),
                                                                      static_cast<uint16_t>(hi - lo + 1), 20, 0, 0, 3});
                            }
                            ps2RadioWheelSetFont(sheet.width, sheet.height, sheet.rgba.data(), s_glyphs.data(),
                                                 static_cast<int>(s_glyphs.size()), 24, 8, 0.55f);
                            std::cerr << "[radio wheel] name font read (" << s_glyphs.size() << " glyphs)" << std::endl;
                        })
                .detach();
        }
        // Draw distance and the per-frame radio work (see lcsSetFarClip).
        if ((g_lcsOrigSetFarClip = runtime.lookupFunction(0x001006A0u)))
            runtime.replaceFunction(0x001006A0u, &lcsSetFarClip);
        if ((g_storiesOrigSetFog = runtime.lookupFunction(0x0029DFD8u)))
            runtime.replaceFunction(0x0029DFD8u, &storiesSetFog);
        if ((g_lcsOrigFrameAspect = runtime.lookupFunction(0x002083A8u)))
            runtime.replaceFunction(0x002083A8u, &lcsFrameAspect);
        if ((g_wideView.setFov = runtime.lookupFunction(0x002083A0u)))
            runtime.replaceFunction(0x002083A0u, &wideSetFov<0x0029199Cu, kLcsCutsceneRunning>);
        if ((g_wideView.spriteCoors = runtime.lookupFunction(0x00275318u)))
            runtime.replaceFunction(0x00275318u, &wideSpriteCoors);
        LcsWorldLod<0x002E9258u, false>::install(runtime);
        LcsWorldLod<0x002E9340u, true>::install(runtime);
        rangeInstall(runtime, {.transformReturn = 0x002CAE38u, .limitTestReturn = 0x002CB958u, .listCounts = {0x003DA0E4u, 0x003DA0E8u, 0u}},
                     0x00144CF0u, 0x002E92E0u, 0x002CB3A0u, &lcsEntityVisibility);
        if ((g_origFindNodes = runtime.lookupFunction(0x00149F78u)))
            runtime.replaceFunction(0x00149F78u, &storiesFindNodes<kLcsRoads>);
        if ((g_origLcsCoorsCloseness = runtime.lookupFunction(0x001492C0u)))
            runtime.replaceFunction(0x001492C0u, &lcsCoorsCloseness);
        if ((g_origLcsVerticalLine = runtime.lookupFunction(0x00175CA8u)))
            runtime.replaceFunction(0x00175CA8u, &lcsVerticalLine);
        ScaleGenerationBefore<0x00215898u, 0x0043BD64u>::install(runtime);
        if ((g_lcsOrigRemoveCar = runtime.lookupFunction(0x00215898u)))
            runtime.replaceFunction(0x00215898u, &lcsRemoveFallenCar);
        ScaleGenerationBefore<0x00212938u, 0x0043BD64u>::install(runtime);
        ScaleGenerationBefore<0x002EC290u, 0x0043BD64u>::install(runtime);
        KeepPedestriansLonger<0x002EC5B0u, 0x0043BD64u>::install(runtime);
        StoriesSpawnHook<kLcsCars>::install(runtime, 0x00212A08u);
        StoriesSpawnHook<kLcsPeds>::install(runtime, 0x002ED880u);
        KeepNearest<0x0021DB60u, 0x00215780u, 1u, 0x003D5AECu, 0x0043BBF0u, 0x0043BD44u>::install(runtime);
        KeepNearest<0x001E0D78u, 0x002ECFD8u, 0u, 0x003D5AE8u, 0x0043BBF0u, 0x0043BD44u>::install(runtime);
        PoolSearchInside<0x00113398u, 0x0013CB70u, 0x001F1908u, 0x0021F8D8u, 0x00224030u, 0x002EB280u, 0x002EC028u, 0x0032F150u>::install(runtime);
        ScriptRoomHook<kLcsPedRoom>::install(runtime);
        ScriptRoomHook<kLcsSeatRoom>::install(runtime);
        ScriptRoomHook<kLcsCarRoom>::install(runtime);
        ps2_game_overrides::detail::lcsTilesInstall(runtime);
        ps2_game_overrides::detail::storiesDrawBuffersInstall(runtime, 0x002B5698u, 0x00212680u, 0x002B54A4u);
        // Mouse-look port probe: identify the callers of candidate engine hooks.
        lcsInstallCallerTrace(runtime);
        // Alloc/InitIopHeap already use HLE bindings in the active LCS config.
        // The guest free wrapper at 0x00382C78 calls 0x00382C00, which exits
        // while .data[0x0039D694] retains its initial -1. Complete that API
        // pairing so movie teardown frees the same physical IOP allocations.
        if (!ps2_game_overrides::bindAddressHandler(runtime, 0x00382C78u, "sceSifFreeIopHeap"))
            throw std::runtime_error("LCS sceSifFreeIopHeap binding failed");
        // Verified LCS code: lw v1,0x40(a0); lw v0,4(v1); jr ra;
        // sltiu v0,v0,1. HLE decoding does not update that legacy active field.
        if (!ps2_game_overrides::bindAddressHandler(runtime, 0x0036A240u, "sceMpegIsEnd"))
            throw std::runtime_error("LCS sceMpegIsEnd binding failed");
        if (!runtime.replaceFunction(0x002B6B20u, &lcsMoviePushEndCode))
            throw std::runtime_error("LCS movie end-code binding failed");
        const auto original = runtime.lookupFunction(0x002B6BF8u);
        if (original != &lcsMovieFinished)
            g_lcsOrigMovieFinished = original;
        g_lcsLastMovieFinishedState = -1;
        if (g_lcsOrigMovieFinished)
            runtime.replaceFunction(0x002B6BF8u, &lcsMovieFinished);
        // Always installed; the wrapper itself follows the "60 FPS" setting.
        if ((g_lcsOrigSphereSeen = runtime.lookupFunction(0x00298CB8u)))
            runtime.replaceFunction(0x00298CB8u, &lcsSphereSeen);
        {
            const auto handler = runtime.lookupFunction(0x002D92B0u);
            if (handler != &lcsVBlankCounter60)
                g_lcsOrigVBlankCounter = handler;
            if (g_lcsOrigVBlankCounter && runtime.replaceFunction(0x002D92B0u, &lcsVBlankCounter60))
                g_ps2Fps60Available.store(true, std::memory_order_relaxed);
        }
        gpsInstallHooks(runtime, false);
    }

    // GPS: the "GPS route" setting (Gameplay Enhancements) is read each
    // frame in the hook; PS2X_GPS_TARGET forces a target for testing. Hooks
    // after the radar draw (LCS 0x117C08, from the HUD at 0x23F438 and the
    // pause map; VCS 0x113418, from the HUD radar section 0x321500 and the pause
    // map) and on the HUD draw that calls it (the line's frame queue).
    void gpsInstallHooks(PS2Runtime &runtime, bool vcs)
    {
        g_gps = vcs ? &kGpsVcs : &kGpsLcs;
        if (vcs)
        {
            const auto map = runtime.lookupFunction(0x0026BE00u);
            if (map != &vcsMapUpdate)
                g_vcsOrigMapUpdate = map;
            const auto menu = runtime.lookupFunction(0x003B5138u);
            if (menu != &vcsMenuUpdate)
                g_vcsOrigMenuUpdate = menu;
            if (g_vcsOrigMapUpdate && g_vcsOrigMenuUpdate &&
                runtime.replaceFunction(0x0026BE00u, &vcsMapUpdate) &&
                runtime.replaceFunction(0x003B5138u, &vcsMenuUpdate))
            {
                ps2SetMapMouseHook(&vcsMenuMouseHook, &vcsMenuWantsCapture);
                ps2SetMapOpenProbe(&vcsMapOpen);
            }
        }
        else
        {
            const auto process = runtime.lookupFunction(0x00339200u);
            if (process != &lcsMenuProcess)
                g_lcsOrigMenuProcess = process;
            if (g_lcsOrigMenuProcess == nullptr || !runtime.replaceFunction(0x00339200u, &lcsMenuProcess))
                std::cerr << "[menu] pause menu hook NOT installed" << std::endl;
        }
        const uint32_t radarDraw = vcs ? 0x00113418u : 0x00117C08u, hudDraw = vcs ? 0x00321500u : 0x0023F438u;
        const auto draw = runtime.lookupFunction(radarDraw);
        if (draw != &lcsRadarDrawGps)
            g_lcsOrigRadarDraw = draw;
        const bool ok = g_lcsOrigRadarDraw && runtime.replaceFunction(radarDraw, &lcsRadarDrawGps);
        std::cerr << "[gps] radar hook " << (ok ? "installed" : "NOT installed") << (vcs ? " (VCS)" : " (LCS)") << std::endl;
        const auto hud = runtime.lookupFunction(hudDraw);
        if (hud != &lcsHudDrawGps)
            g_lcsOrigHudDraw = hud;
        if (g_lcsOrigHudDraw)
            runtime.replaceFunction(hudDraw, &lcsHudDrawGps);
    }
}

PS2_REGISTER_GAME_OVERRIDE("GTA Liberty City Stories (SLUS_214.23)", "SLUS_214.23", 0x001C6A60u, 0xDC486B9Du, &applyGtaLcsUs)

// The GPS route for the host overlay (ps2_runtime.cpp): points in the game's
// HUD space (480x272; NaN = break) and the radar circle; false when the game
// has not drawn its radar in the last quarter second.
bool ps2GpsOverlay(std::vector<std::array<float, 3>> &points, float circle[3], uint8_t color[4],
                   std::vector<std::array<float, 3>> &points2, uint8_t color2[4])
{
    std::lock_guard<std::mutex> lock(g_gpsOverlayMutex);
    const auto now = std::chrono::steady_clock::now();
    const bool stale = now - g_gpsOverlay.stamp > std::chrono::seconds(2) ||
                       now - g_gpsHudDrawnAt > std::chrono::milliseconds(250);
    if (std::getenv("PS2X_GPS_LOG"))
    {
        static int s_last = -1;
        const int state = g_gpsOverlayHidden ? 1 : (g_gpsOverlay.points.size() < 2u && g_gpsOverlay.points2.size() < 2u) ? 2 : stale ? 3 : 0;
        if (state != s_last)
            std::cerr << "[gps] host overlay " << (state == 0 ? "shown" : state == 1 ? "flash-hidden" : state == 2 ? "empty" : "stale")
                      << " (queue " << g_gpsQueueHead << ")" << std::endl;
        s_last = state;
    }
    if (g_gpsOverlayHidden || (g_gpsOverlay.points.size() < 2u && g_gpsOverlay.points2.size() < 2u) || stale)
        return false;
    points = g_gpsOverlay.points;
    points2 = g_gpsOverlay.points2;
    std::copy(g_gpsOverlay.color2, g_gpsOverlay.color2 + 4, color2);
    std::copy(g_gpsOverlay.circle, g_gpsOverlay.circle + 3, circle);
    std::copy(g_gpsOverlay.color, g_gpsOverlay.color + 4, color);
    return true;
}
