#pragma once

#include <cstdint>
#include <string>
#include <vector>

// One-time captures of game textures by replacement key, for art built on top of
// the game's own texture (the HUD font sheet the tutorial prompts live in): that
// texture comes from the player's disc, so it is captured from the running game
// instead of shipping with the source. The renderer writes the decoded texture as
// a PNG to `path` the first time a texture with this key is drawn.
// keyName: "<tex0Hash>-<clutHash>-<bits>.png", as in a texture pack.
void gsTextureCaptureRequest(const std::string &keyName, const std::string &path);

// The pending requests, for a renderer serving them (the GL renderer reads
// them directly). The generation changes whenever the set does; Take returns
// a request's path and removes it ("" when it is no longer pending).
bool gsTextureCaptureWanted();
uint64_t gsTextureCaptureGeneration();
void gsTextureCaptureNames(std::vector<std::string> &out);
std::string gsTextureCaptureTake(const std::string &keyName);
