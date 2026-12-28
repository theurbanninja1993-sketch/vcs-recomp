#pragma once
// The performance display over the picture (Display options): which lines it
// shows is a set of these, saved as `performance_items` by name.
#include <cstdint>
#include <string>

enum PS2PerfItem : uint32_t
{
    kPerfShown = 1u << 0,
    kPerfGame = 1u << 1,
    kPerfDrawn = 1u << 2,
    kPerfWindow = 1u << 3,
    kPerfFrameTime = 1u << 4,
    kPerfGraph = 1u << 5,
    kPerfLow = 1u << 6,
    kPerfSmooth = 1u << 7,
    kPerfResolution = 1u << 8,
    kPerfProcessor = 1u << 9,
    kPerfMemory = 1u << 10,
};
constexpr uint32_t kPerfDefault = kPerfShown | kPerfGame | kPerfDrawn | kPerfFrameTime;

struct PS2PerfItemInfo
{
    uint32_t bit;
    const char *name;  // in the settings file
    const char *label; // in the menu
    const char *hint;
};
constexpr PS2PerfItemInfo kPerfItems[] = {
    {kPerfShown, "shown", "Pictures shown per second", "Different pictures on the screen, with those smooth motion adds."},
    {kPerfGame, "game", "Game speed", "60 is full speed. Below it the whole game runs slow."},
    {kPerfDrawn, "drawn", "Pictures the game draws", "Only the game's own: 30, or 60 with the 60 FPS option."},
    {kPerfWindow, "window", "Window refreshes", "How often the window is refreshed, with a new picture or not."},
    {kPerfFrameTime, "frametime", "Frame time", "How long each picture stays up, on average, and the longest."},
    {kPerfGraph, "graph", "Frame time graph", "The last pictures; a spike is a stutter."},
    {kPerfLow, "low", "1% low", "The rate during the slowest 1% of the last pictures."},
    {kPerfSmooth, "smooth", "Smooth motion", "How many pictures a second it adds."},
    {kPerfResolution, "resolution", "Resolution", "What the game is drawn at, and the window's size."},
    {kPerfProcessor, "processor", "Processor use", "Of this game; 100% is the whole processor."},
    {kPerfMemory, "memory", "Memory use", "Of this game."},
};

uint32_t ps2PerfItemsFromNames(const std::string &names); // "shown,game"; unknown ones are passed over
std::string ps2PerfItemsToNames(uint32_t items);

struct PS2PerfFrame
{
    uint64_t vblanks = 0; // the game's clock
    uint64_t drawn = 0;   // the game's own pictures
    uint64_t shown = 0;   // different pictures put on the screen
    bool smooth = false;  // smooth motion is wanted
    unsigned between = 0; // pictures it adds now
    uint32_t width = 0, height = 0, scale = 1;
};
// Once per host frame, between BeginDrawing and EndDrawing.
void ps2PerfOverlayDraw(uint32_t items, const PS2PerfFrame &frame);
