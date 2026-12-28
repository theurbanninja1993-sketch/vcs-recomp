#pragma once

// Textures straight from a Stories game's own files (LCS/VCS, PS2): the
// frontend art is a texture dictionary resource ("xet" magic, Rockstar
// Leeds' relocatable format) packed as a zlib stream inside the zlib-packed
// PS2/GAME.DTZ. Used for the radio wheel's station logos, so they exist from
// the first start without the game having shown them.

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

struct Ps2StoriesTexture
{
    std::string name;
    int width = 0, height = 0;
    std::vector<uint8_t> rgba; // straight alpha, 8 bits per channel
    // How a PCSX2-format texture pack names this texture once the game has
    // uploaded it: "<TEX0 hash>-<clutHash>-<gsBits>". The TEX0 half depends
    // on where it lands in GS memory, so match on these two.
    uint64_t clutHash = 0;
    uint32_t gsBits = 0;
};

// The two games' raster layouts (see ps2_stories_xtx.cpp).
enum class Ps2StoriesLayout
{
    Vcs, // pixels at raster +0x8, flags +0xC; indices in plain rows
    Lcs, // pixels at raster +0x0, flags +0x4; indices pre-swizzled for upload
};

// A whole zlib stream (GAME.DTZ, the maps' .LVZ); empty if it is not one.
std::vector<uint8_t> ps2StoriesInflate(const std::vector<uint8_t> &packed);

// Decodes the named textures from a streaming archive (MODELS/GTA3PS2.IMG,
// GTA3PS2.IMG): its texture dictionaries start on 2 KB sectors, uncompressed.
// Each name is taken from the first dictionary that has it.
std::vector<Ps2StoriesTexture> ps2StoriesReadArchiveTextures(const std::filesystem::path &archive,
                                                             const std::vector<std::string> &names,
                                                             Ps2StoriesLayout layout = Ps2StoriesLayout::Vcs);

// Decodes the named textures from the GAME.DTZ dictionary that holds the
// first of `names` (4- and 8-bit palettised). Returns the ones found.
std::vector<Ps2StoriesTexture> ps2StoriesReadTextures(const std::filesystem::path &gameDtz,
                                                      const std::vector<std::string> &names,
                                                      Ps2StoriesLayout layout = Ps2StoriesLayout::Vcs);
