#ifndef PS2_GAME_OVERRIDES_H
#define PS2_GAME_OVERRIDES_H

#include "runtime/ps2_camera.h"
#include <cstdint>
#include <string>
#include <string_view>

class PS2Runtime;

namespace ps2_game_overrides
{
    using ApplyFn = void (*)(PS2Runtime &runtime);

    struct Descriptor
    {
        const char *name = "";
        const char *elfName = "";
        uint32_t entry = 0;
        uint32_t crc32 = 0;
        ApplyFn apply = nullptr;
    };

    class AutoRegister
    {
    public:
        explicit AutoRegister(const Descriptor &descriptor);
    };

    void registerDescriptor(const Descriptor &descriptor);

    // Reads the active camera (TheCamera.Cams[0], 0x6F4540) and publishes it for
    // the reprojection pass. Called from the present path once per presented
    // frame: the view-window hook only runs when the game sets the window, so a
    // camera published only from there goes stale in between (the log showed
    // publishes at frames 1554, 1581, 1582, 1633, ...). The CCam itself is
    // updated every frame, so reading it here gives one fresh sample per picture.
    void publishCameraFrame(const uint8_t *rdram);
    // The same camera, read without publishing it (safe from the game thread):
    // what the GS latch attaches to each presented picture.
    bool readCamera(const uint8_t *rdram, Ps2CameraState &out);

    // True while the game is playing a cutscene (in-engine or FMV). The
    // synthesis is skipped there: the cutscenes feed the GS only a couple of
    // times a second, so the interpolation's picture pair goes stale and the
    // screen freezes on the last composable frame.
    bool isInCutscene(const uint8_t *rdram);
    bool supportsHighDetailModels();
    void applyMatching(PS2Runtime &runtime, const std::string &elfPath, uint32_t entry, uint32_t crc32, bool crc32Valid);

    // Runtime helper for game-specific modules:
    // bind an address to an existing syscall/stub handler by name.
    bool bindAddressHandler(PS2Runtime &runtime, uint32_t address, std::string_view handlerName);
}

#define PS2_GAME_OVERRIDE_JOIN2(a, b) a##b
#define PS2_GAME_OVERRIDE_JOIN(a, b) PS2_GAME_OVERRIDE_JOIN2(a, b)

#define PS2_REGISTER_GAME_OVERRIDE(NAME_LITERAL, ELF_NAME_LITERAL, ENTRY_U32, CRC32_U32, APPLY_FN)      \
    namespace                                                                                             \
    {                                                                                                     \
        static const ps2_game_overrides::Descriptor PS2_GAME_OVERRIDE_JOIN(kPs2OverrideDesc_, __LINE__) \
        {                                                                                                 \
            NAME_LITERAL,                                                                                 \
            ELF_NAME_LITERAL,                                                                             \
            static_cast<uint32_t>(ENTRY_U32),                                                             \
            static_cast<uint32_t>(CRC32_U32),                                                             \
            APPLY_FN                                                                                      \
        };                                                                                                \
        static const ps2_game_overrides::AutoRegister PS2_GAME_OVERRIDE_JOIN(kPs2OverrideReg_, __LINE__)\
            (PS2_GAME_OVERRIDE_JOIN(kPs2OverrideDesc_, __LINE__));                                       \
    }

#endif // PS2_GAME_OVERRIDES_H
