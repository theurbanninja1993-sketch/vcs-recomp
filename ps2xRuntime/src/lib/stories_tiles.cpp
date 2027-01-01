// LCS: more detail around the player than the disc's map tiles hold ("Ultra" and "High fidelity").
//
// The map (MODELS/INDUST, COMMER, SUBURB .LVZ/.IMG) is cut into hexagons 100
// units across. Each has its own list of everything to draw while the camera is
// in it, out to the horizon: detailed models close by and, for what is farther,
// single rough stand-ins. Trees and small things are just not listed far away.
// So all of it changes at once when the camera crosses into the next hexagon,
// 100 to 300 units ahead, and no draw distance reaches that.
//
// Here a hexagon gets the lists of the hexagons around it as well (<rings> of
// them): an object is there if any of those lists it, and a rough stand-in is
// left out if any of those shows what it stands for. The change is still there,
// 100 units farther out per ring.
//
// Every model and texture of the three islands is 35 MB together. They are kept
// above the game's 32 MB (PS2_GUEST_RAM_SIZE), where the lists built here point.
// The game still loads its own hexagon, and frees it, as always.
//
// It makes a display list of each model the first time it is drawn, on its own
// heap. Those of so many models are up to 2 MB, and the heap has less left than
// that: the game then frees all it can and tries again, without end. So these
// lists are above the 32 MB too.
//
// SLUS_214.23, cWorldStream (this = s):
//   s+0x14 the island: +0x00 table {model/texture, display list} by id,
//          +0x04 + 8*y {first hexagon of row y, its x}, hexagons 0x20 bytes,
//          +0x18 of those the position in the .IMG
//   s+0x24, s+0x28 and s+0x54, s+0x58: hexagon shown / the other one (being
//          faded out or loaded): begin and end of a list of file addresses
//   s+0x34, 0x38 and s+0x64, 0x68: their x and y
//   s+0x48 not 0: a special hexagon (interiors), not one of the grid
//   s+0x3034 list for what is sorted by distance, 12 bytes each, room for 1024
//   0x1FF9E0 makes the loaded hexagon the shown one
//   0x1FF130 ends the fade: forgets the models of the other hexagon
//   0x150478 (heap, bytes) allocates: called for display lists with the return
//          addresses 0x203520 and 0x203698; 0x150740 (heap, address) frees and
//          0x14F538 (heap, address) tells the size
// A hexagon in the .IMG (addresses count from 0x20 before its data):
//   +0x20 its ids: {id, address}, +0x24 their number (16 bits),
//   +0x28 8 addresses: begin of the objects of the 7 passes, end of the last
//   an object is 0x50 bytes: id (bit 15: hidden), model, bounds as 4 halves
//   (in the world), a pointer, a matrix whose position counts from the middle
//   of the hexagon. Sorted by id in each pass; the game relies on it.
//   A texture is {address of its pixels, format}; models hold no addresses.
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_stories_xtx.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ps2_game_overrides::detail
{
    namespace
    {
        constexpr uint32_t kObjectBytes = 0x50u, kPasses = 7u, kFileBase = 0x20u;
        constexpr int kColumns = 64, kRows = 46;

        // The port's part of the RAM.
        constexpr uint32_t kSlotBytes = 0x80000u, kSlots = 4u;
        constexpr uint32_t kSlotBase = PS2_GUEST_RAM_SIZE + 0x10000u;
        constexpr uint32_t kSortedBase = kSlotBase + kSlots * kSlotBytes;
        constexpr uint32_t kSortedBytes = 0x18000u; // 8192 objects
        constexpr uint32_t kModelBase = kSortedBase + kSortedBytes;
        constexpr uint32_t kListBytes = 0x01000000u, kListBase = PS2_RAM_SIZE - kListBytes; // display lists
        constexpr uint32_t kDrawBytes = 0x00400000u, kDrawBase = kListBase - 2u * kDrawBytes; // see storiesDrawBuffersInstall

        uint32_t load32(const uint8_t *p)
        {
            uint32_t v;
            std::memcpy(&v, p, sizeof(v));
            return v;
        }
        uint16_t load16(const uint8_t *p)
        {
            uint16_t v;
            std::memcpy(&v, p, sizeof(v));
            return v;
        }
        float loadFloat(const uint8_t *p)
        {
            float v;
            std::memcpy(&v, p, sizeof(v));
            return v;
        }
        uint32_t guest32(const uint8_t *rdram, uint32_t address)
        {
            return load32(rdram + (address & PS2_RAM_MASK));
        }
        void setGuest32(uint8_t *rdram, uint32_t address, uint32_t value)
        {
            std::memcpy(rdram + (address & PS2_RAM_MASK), &value, sizeof(value));
        }
        bool guestPointer(uint32_t address)
        {
            return address >= 0x00100000u && address < PS2_GUEST_RAM_SIZE - 0x1000u;
        }

        struct Object
        {
            std::array<uint8_t, kObjectBytes> raw{}; // position in the world
            uint32_t pass = 0;
            uint16_t id() const { return load16(raw.data()) & 0x7FFFu; }
            float x() const { return loadFloat(raw.data() + 0x40); }
            float y() const { return loadFloat(raw.data() + 0x44); }
        };

        struct Hexagon
        {
            int x = 0, y = 0;
            float midX = 0.0f, midY = 0.0f;
            uint32_t position = 0u;         // in the .IMG
            std::vector<uint32_t> objects;  // of Island::objects
            std::vector<uint32_t> resources; // ids
        };

        struct Island
        {
            std::vector<Object> objects;
            std::vector<Hexagon> hexagons;
            std::array<int, kColumns * kRows> grid{};
            std::vector<uint32_t> address;                                  // of each id's copy, 0: none
            std::unordered_map<uint16_t, std::unordered_set<int>> replaced; // rough stand-in: hexagons that show the real thing
            const Hexagon *at(int x, int y) const
            {
                const int i = x < 0 || y < 0 || x >= kColumns || y >= kRows ? -1 : grid[y * kColumns + x];
                return i < 0 ? nullptr : &hexagons[i];
            }
        };

        constexpr std::array<const char *, 3> kIslandFiles{"INDUST", "COMMER", "SUBURB"};
        std::array<Island, 3> g_islands;
        std::array<std::atomic<bool>, 3> g_islandReady{};
        std::atomic<bool> g_islandsDone{false};
        uint32_t g_nextSlot = 0u;

        bool tilesLog()
        {
            static const bool on = std::getenv("PS2X_TILE_LOG") != nullptr;
            return on;
        }

        // 0: off. PS2X_TILE_RINGS=<n> overrides.
        int tileRings()
        {
            static const int env = []()
            {
                const char *value = std::getenv("PS2X_TILE_RINGS");
                return value ? std::clamp(std::atoi(value), 0, 4) : -1;
            }();
            return env >= 0 ? env : ps2HostSettings().highFidelity ? 3 : ps2HostSettings().noPopIn ? 1 : 0;
        }

        // As much again around the hexagon this many farther on the way the
        // camera came. PS2X_TILE_AHEAD=<n> overrides.
        int tilesAhead()
        {
            static const int env = []()
            {
                const char *value = std::getenv("PS2X_TILE_AHEAD");
                return value ? std::clamp(std::atoi(value), 0, 6) : -1;
            }();
            return env >= 0 ? env : ps2HostSettings().highFidelity ? 2 : 0;
        }

        // Frames of the fade between two hexagons: the game's own is 15, half a
        // second at its 30 a second. PS2X_TILE_FADE=<n> overrides.
        int fadeFrames()
        {
            static const int env = []()
            {
                const char *value = std::getenv("PS2X_TILE_FADE");
                return value ? std::clamp(std::atoi(value), 15, 240) : -1;
            }();
            return env >= 0 ? env : ps2HostSettings().highFidelity ? 45 : ps2HostSettings().noPopIn ? 30 : 15;
        }

        int hexDistance(const Hexagon &a, const Hexagon &b)
        {
            // Odd rows are half a hexagon to the left of even ones.
            const int qa = a.x - (a.y + (a.y & 1)) / 2, qb = b.x - (b.y + (b.y & 1)) / 2;
            const int dq = qa - qb, dr = a.y - b.y;
            return std::max({std::abs(dq), std::abs(dr), std::abs(dq + dr)});
        }

        std::vector<int> hexagonsWithin(const Island &island, const Hexagon &middle, int rings)
        {
            std::vector<int> found;
            for (int y = middle.y - rings; y <= middle.y + rings; ++y)
                for (int x = middle.x - rings - 1; x <= middle.x + rings + 1; ++x)
                    if (const Hexagon *hexagon = island.at(x, y); hexagon && hexDistance(*hexagon, middle) <= rings)
                        found.push_back(static_cast<int>(hexagon - island.hexagons.data()));
            std::stable_sort(found.begin(), found.end(), [&](int a, int b)
                             { return hexDistance(island.hexagons[a], middle) < hexDistance(island.hexagons[b], middle); });
            return found;
        }

        // Rough stand-ins: listed far away, but not in the hexagons nearest to
        // where they are. Those, and what is joined to them without it, show
        // the real thing.
        void findStandIns(Island &island)
        {
            std::unordered_map<uint16_t, std::unordered_set<int>> listed;
            std::unordered_map<uint16_t, uint32_t> any;
            for (size_t h = 0; h < island.hexagons.size(); ++h)
                for (const uint32_t o : island.hexagons[h].objects)
                {
                    listed[island.objects[o].id()].insert(static_cast<int>(h));
                    any.emplace(island.objects[o].id(), o);
                }
            for (const auto &[id, in] : listed)
            {
                const Object &object = island.objects[any[id]];
                const auto distance = [&](int h)
                { return std::hypot(object.x() - island.hexagons[h].midX, object.y() - island.hexagons[h].midY); };
                std::array<int, 3> nearest{-1, -1, -1};
                for (int h = 0; h < static_cast<int>(island.hexagons.size()); ++h)
                    for (size_t i = 0; i < nearest.size(); ++i)
                        if (nearest[i] < 0 || distance(h) < distance(nearest[i]))
                        {
                            for (size_t j = nearest.size() - 1; j > i; --j)
                                nearest[j] = nearest[j - 1];
                            nearest[i] = h;
                            break;
                        }
                if (std::any_of(nearest.begin(), nearest.end(), [&](int h) { return h < 0 || in.count(h) != 0u; }))
                    continue;
                std::unordered_set<int> without(nearest.begin(), nearest.end());
                std::vector<int> open(nearest.begin(), nearest.end());
                while (!open.empty())
                {
                    const int h = open.back();
                    open.pop_back();
                    for (const int n : hexagonsWithin(island, island.hexagons[h], 1))
                        if (in.count(n) == 0u && without.count(n) == 0u && distance(n) < 600.0f)
                        {
                            without.insert(n);
                            open.push_back(n);
                        }
                }
                island.replaced.emplace(id, std::move(without));
            }
        }

        // Reads an island and copies its models and textures to rdram + next.
        bool readIsland(const char *name, Island &island, uint8_t *rdram, uint32_t &next)
        {
            const std::filesystem::path base = PS2Runtime::getIoPaths().cdRoot / "MODELS";
            std::ifstream index(base / (std::string(name) + ".LVZ"), std::ios::binary);
            std::ifstream file(base / (std::string(name) + ".IMG"), std::ios::binary);
            if (!index || !file)
                return false;
            const std::vector<uint8_t> packed((std::istreambuf_iterator<char>(index)), std::istreambuf_iterator<char>());
            const std::vector<uint8_t> level = ps2StoriesInflate(packed);
            if (level.size() < 0x400u || std::memcmp(level.data(), "DLRW", 4) != 0)
                return false;

            struct Resource
            {
                std::vector<uint8_t> data, pixels;
                uint32_t format = 0u;
                bool texture = false;
            };
            std::map<uint32_t, Resource> resources;
            std::map<std::array<uint32_t, 2>, uint32_t> known; // {pass and id, model}: index
            island.grid.fill(-1);
            std::vector<uint8_t> hex;
            for (int y = 0; y + 1 < kRows; ++y)
            {
                const uint32_t begin = load32(&level[0x24 + 8 * y]), end = load32(&level[0x2C + 8 * y]);
                const int firstX = static_cast<int>(load32(&level[0x28 + 8 * y]));
                if (begin > end || end > level.size() || (end - begin) % 0x20u != 0u)
                    return false;
                for (uint32_t i = 0; i < (end - begin) / 0x20u; ++i)
                {
                    const uint8_t *entry = &level[begin + 0x20u * i];
                    const uint32_t size = load32(entry + 0x08), relocations = load32(entry + 0x10), count = load32(entry + 0x14);
                    const int x = firstX + static_cast<int>(i);
                    if (std::memcmp(entry, "DLRW", 4) != 0 || size < 0x100u || size > 0x400000u || x < 0 || x >= kColumns ||
                        relocations > size || count > (size - relocations) / 4u)
                        continue;
                    hex.assign(size, 0u);
                    file.seekg(static_cast<std::streamoff>(load32(entry + 0x18)));
                    if (!file.read(reinterpret_cast<char *>(hex.data() + kFileBase), size - kFileBase))
                        return false;
                    const auto valid = [&](uint32_t at, uint32_t bytes) { return at >= kFileBase && at <= size && bytes <= size - at; };

                    Hexagon hexagon;
                    hexagon.x = x;
                    hexagon.y = y;
                    hexagon.midX = (static_cast<float>(x) + 0.5f - 0.5f * static_cast<float>(y & 1)) * 100.0f - 2000.0f;
                    hexagon.midY = (static_cast<float>(y) + 0.5f) * 86.6f - 2000.0f;
                    hexagon.position = load32(entry + 0x18);

                    const uint32_t table = load32(&hex[0x20]), ids = load16(&hex[0x24]);
                    std::array<uint32_t, kPasses + 1> pass{};
                    for (uint32_t p = 0; p <= kPasses; ++p)
                        pass[p] = load32(&hex[0x28 + 4 * p]);
                    if ((ids != 0u && !valid(table, ids * 8u)) || !std::is_sorted(pass.begin(), pass.end()) ||
                        !valid(pass[0], pass[kPasses] - pass[0]))
                        return false;

                    // What there is in the file, to know where each thing ends.
                    std::set<uint32_t> starts{table, pass[0], pass[kPasses], relocations, size};
                    if (const uint32_t more = load32(&hex[0x4C]))
                        starts.insert(more);
                    std::unordered_set<uint32_t> relocated;
                    for (uint32_t r = 0; r < count; ++r)
                        relocated.insert(load32(&hex[relocations + 4 * r]));
                    std::vector<std::array<uint32_t, 2>> list; // id, address
                    for (uint32_t r = 0; r < ids; ++r)
                    {
                        const uint32_t id = load32(&hex[table + 8 * r]), at = load32(&hex[table + 8 * r + 4]);
                        if (id >= 0x8000u || !valid(at, 8u))
                            return false;
                        list.push_back({id, at});
                        starts.insert(at);
                        if (relocated.count(at) != 0u)
                            starts.insert(load32(&hex[at]));
                    }
                    const auto until = [&](uint32_t at) { const auto n = starts.upper_bound(at); return n == starts.end() ? size : *n; };
                    // The next thing may start later than this one ends (what
                    // is between belongs to neither): the shortest copy is it.
                    const auto keep = [&](std::vector<uint8_t> &to, uint32_t at)
                    {
                        const uint32_t bytes = until(at) - at;
                        if (to.empty() || bytes < to.size())
                            to.assign(hex.begin() + at, hex.begin() + at + bytes);
                    };
                    for (const auto &[id, at] : list)
                    {
                        Resource &resource = resources[id];
                        hexagon.resources.push_back(id);
                        if (relocated.count(at) != 0u)
                        {
                            const uint32_t pixels = load32(&hex[at]);
                            if (!valid(pixels, 16u))
                                return false;
                            resource.texture = true;
                            resource.format = load32(&hex[at + 4]);
                            keep(resource.pixels, pixels);
                        }
                        else
                            keep(resource.data, at);
                    }
                    for (uint32_t p = 0; p < kPasses; ++p)
                        for (uint32_t at = pass[p]; at + kObjectBytes <= pass[p + 1]; at += kObjectBytes)
                        {
                            Object object;
                            std::memcpy(object.raw.data(), &hex[at], kObjectBytes);
                            object.pass = p;
                            const float wx = object.x() + hexagon.midX, wy = object.y() + hexagon.midY;
                            std::memcpy(object.raw.data() + 0x40, &wx, 4);
                            std::memcpy(object.raw.data() + 0x44, &wy, 4);
                            const uint16_t id = object.id();
                            std::memcpy(object.raw.data(), &id, 2); // the game sets bit 15 itself
                            const auto [found, isNew] = known.try_emplace({p << 16 | id, load16(object.raw.data() + 2)},
                                                                          static_cast<uint32_t>(island.objects.size()));
                            if (isNew)
                                island.objects.push_back(object);
                            hexagon.objects.push_back(found->second);
                        }
                    island.grid[y * kColumns + x] = static_cast<int>(island.hexagons.size());
                    island.hexagons.push_back(std::move(hexagon));
                }
            }

            const auto place = [&](const std::vector<uint8_t> &bytes) -> uint32_t
            {
                if (bytes.size() > kDrawBase - next)
                    return 0u;
                const uint32_t at = next;
                std::memcpy(rdram + at, bytes.data(), bytes.size());
                next += (static_cast<uint32_t>(bytes.size()) + 63u) & ~63u;
                return at;
            };
            island.address.assign(resources.empty() ? 0u : resources.rbegin()->first + 1u, 0u);
            for (auto &[id, resource] : resources)
            {
                if (resource.texture)
                {
                    const uint32_t pixels = place(resource.pixels);
                    if (pixels == 0u)
                        return false;
                    resource.data.assign(16u, 0u);
                    std::memcpy(resource.data.data(), &pixels, 4);
                    std::memcpy(resource.data.data() + 4, &resource.format, 4);
                }
                if ((island.address[id] = place(resource.data)) == 0u)
                    return false;
            }
            findStandIns(island);
            return true;
        }

        void readIslands(uint8_t *rdram, size_t first)
        {
            uint32_t next = kModelBase;
            for (size_t i = 0; i < g_islands.size(); ++i)
            {
                const size_t n = (first + i) % g_islands.size();
                const auto start = std::chrono::steady_clock::now();
                bool good = false;
                try
                {
                    good = readIsland(kIslandFiles[n], g_islands[n], rdram, next);
                }
                catch (const std::exception &)
                {
                }
                if (good)
                    g_islandReady[n].store(true, std::memory_order_release);
                std::fprintf(stderr, "[tiles] %s: %s, %zu hexagons, %zu objects, %zu stand-ins, %.1f MB used, %lld ms\n", kIslandFiles[n],
                             good ? "read" : "not usable", g_islands[n].hexagons.size(), g_islands[n].objects.size(),
                             g_islands[n].replaced.size(), static_cast<double>(next - kModelBase) / 1048576.0,
                             static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()));
            }
            g_islandsDone.store(true, std::memory_order_release);
        }

        // What to draw from this hexagon, sorted by pass and id.
        std::vector<uint32_t> mergedObjects(const Island &island, const Hexagon &hexagon, const std::vector<int> &around)
        {
            std::unordered_set<uint16_t> own;
            for (const uint32_t o : hexagon.objects)
                own.insert(island.objects[o].id());
            const auto dropped = [&](uint16_t id)
            {
                const auto standIn = island.replaced.find(id);
                return standIn != island.replaced.end() &&
                       std::any_of(around.begin(), around.end(), [&](int h) { return standIn->second.count(h) != 0u; });
            };
            std::set<uint32_t> all;
            for (const int h : around)
                for (const uint32_t o : island.hexagons[h].objects)
                    if (!dropped(island.objects[o].id()))
                        all.insert(o);
            // Nothing new near a stand-in: the disc has a gap there. Keep it.
            std::vector<uint32_t> added;
            for (const uint32_t o : all)
                if (own.count(island.objects[o].id()) == 0u)
                    added.push_back(o);
            for (const uint32_t o : hexagon.objects)
            {
                const Object &object = island.objects[o];
                if (all.count(o) == 0u && std::none_of(added.begin(), added.end(), [&](uint32_t n)
                                                       { return std::abs(island.objects[n].x() - object.x()) < 120.0f &&
                                                                std::abs(island.objects[n].y() - object.y()) < 120.0f; }))
                    all.insert(o);
            }
            std::vector<uint32_t> sorted(all.begin(), all.end());
            std::stable_sort(sorted.begin(), sorted.end(), [&](uint32_t a, uint32_t b)
                             { const Object &x = island.objects[a], &y = island.objects[b];
                               return x.pass != y.pass ? x.pass < y.pass : x.id() < y.id(); });
            return sorted;
        }

        // Display lists: a header of 16 bytes with the size, then the list. The
        // same models are drawn again and again, so what is freed is kept for
        // the next list of the same size. All on the game's thread.
        std::unordered_map<uint32_t, std::vector<uint32_t>> g_freeLists;
        uint32_t g_nextList = kListBase;

        uint32_t allocateList(uint8_t *rdram, uint32_t bytes)
        {
            if (bytes == 0u || bytes > 0x100000u)
                return 0u;
            const uint32_t size = (bytes + 16u + 63u) & ~63u;
            uint32_t at = 0u;
            if (const auto freed = g_freeLists.find(size); freed != g_freeLists.end() && !freed->second.empty())
            {
                at = freed->second.back();
                freed->second.pop_back();
            }
            else if (size <= PS2_RAM_SIZE - g_nextList)
            {
                at = g_nextList;
                g_nextList += size;
            }
            else
                return 0u; // the game's heap, then
            setGuest32(rdram, at, size);
            return at + 16u;
        }

        // The hexagon's file in the game's memory gets lists of ours.
        void enlargeHexagon(uint8_t *rdram, uint32_t s)
        {
            const int rings = tileRings();
            const uint32_t list = guest32(rdram, s + 0x54u), listEnd = guest32(rdram, s + 0x58u), level = guest32(rdram, s + 0x14u);
            if (rings == 0 || list == listEnd || !guestPointer(list) || !guestPointer(level) || guest32(rdram, s + 0x48u) != 0u)
                return;
            const uint32_t file = guest32(rdram, list);
            const uint32_t x = guest32(rdram, s + 0x64u), y = guest32(rdram, s + 0x68u);
            if (!guestPointer(file) || x >= static_cast<uint32_t>(kColumns) || y + 1u >= static_cast<uint32_t>(kRows))
                return;

            static std::atomic<bool> s_started{false};
            if (!s_started.exchange(true))
            {
                const uint32_t island = guest32(rdram, s + 0x10u);
                std::thread(readIslands, rdram, island >= 1u && island <= 3u ? island - 1u : 0u).detach();
                // The game is on its loading screen: have the first one ready.
                for (int i = 0; i < 400 && !g_islandsDone.load(std::memory_order_acquire) &&
                                std::none_of(g_islandReady.begin(), g_islandReady.end(), [](const auto &r) { return r.load(); });
                     ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            const uint32_t row = guest32(rdram, level + 4u + 8u * y), rowEnd = guest32(rdram, level + 4u + 8u * (y + 1u));
            const uint32_t entry = row + 0x20u * (x - guest32(rdram, level + 8u + 8u * y));
            if (!guestPointer(row) || entry < row || entry >= rowEnd)
                return;
            const uint32_t position = guest32(rdram, entry + 0x18u);
            const Island *island = nullptr;
            const Hexagon *hexagon = nullptr;
            for (size_t n = 0; n < g_islands.size() && !hexagon; ++n)
                if (g_islandReady[n].load(std::memory_order_acquire))
                {
                    const Hexagon *found = g_islands[n].at(static_cast<int>(x), static_cast<int>(y));
                    // The same place can be a hexagon of two islands: the
                    // table of models tells them apart.
                    if (found && found->position == position && g_islands[n].address.size() <= guest32(rdram, level + 0x17Cu))
                    {
                        island = &g_islands[n];
                        hexagon = found;
                    }
                }
            const uint32_t listed = guest32(rdram, file);
            const bool ours = (listed & PS2_RAM_MASK) >= PS2_GUEST_RAM_SIZE;
            if (!hexagon || (!ours && load16(rdram + ((file + 4u) & PS2_RAM_MASK)) != hexagon->resources.size()))
                return;

            const auto start = std::chrono::steady_clock::now();
            std::vector<int> around = hexagonsWithin(*island, *hexagon, rings);
            const uint32_t shownX = guest32(rdram, s + 0x34u), shownY = guest32(rdram, s + 0x38u);
            if (const Hexagon *from = tilesAhead() > 0 && shownX < 64u && shownY < 64u ? island->at(static_cast<int>(shownX), static_cast<int>(shownY)) : nullptr;
                from && from != hexagon && hexDistance(*from, *hexagon) <= 2)
            {
                const float dx = hexagon->midX - from->midX, dy = hexagon->midY - from->midY;
                const float scale = 100.0f * static_cast<float>(tilesAhead()) / std::hypot(dx, dy);
                const float x2 = hexagon->midX + dx * scale, y2 = hexagon->midY + dy * scale;
                const Hexagon *ahead = nullptr;
                for (const Hexagon &h : island->hexagons)
                    if (!ahead || std::hypot(h.midX - x2, h.midY - y2) < std::hypot(ahead->midX - x2, ahead->midY - y2))
                        ahead = &h;
                for (const int h : hexagonsWithin(*island, *ahead, rings))
                    if (std::find(around.begin(), around.end(), h) == around.end())
                        around.push_back(h);
            }
            const std::vector<uint32_t> objects = mergedObjects(*island, *hexagon, around);
            std::set<uint32_t> ids;
            for (const int h : around)
                ids.insert(island->hexagons[h].resources.begin(), island->hexagons[h].resources.end());
            const uint32_t idBytes = static_cast<uint32_t>(ids.size()) * 8u, objectBytes = static_cast<uint32_t>(objects.size()) * kObjectBytes;
            if (objects.size() * 12u > kSortedBytes || idBytes + objectBytes + 0x40u > kSlotBytes)
                return;

            const uint32_t slot = kSlotBase + (g_nextSlot++ % kSlots) * kSlotBytes;
            uint32_t at = slot;
            for (const uint32_t id : ids)
            {
                setGuest32(rdram, at, id);
                setGuest32(rdram, at + 4u, island->address[id]);
                at += 8u;
            }
            at = (at + 63u) & ~63u;
            setGuest32(rdram, file, slot);
            const uint16_t number = static_cast<uint16_t>(ids.size());
            std::memcpy(rdram + ((file + 4u) & PS2_RAM_MASK), &number, sizeof(number));
            uint32_t pass = 0u;
            for (const uint32_t o : objects)
            {
                const Object &object = island->objects[o];
                for (; pass <= object.pass; ++pass)
                    setGuest32(rdram, file + 8u + 4u * pass, at);
                std::memcpy(rdram + at, object.raw.data(), kObjectBytes);
                const float px = object.x() - hexagon->midX, py = object.y() - hexagon->midY;
                std::memcpy(rdram + at + 0x40u, &px, 4);
                std::memcpy(rdram + at + 0x44u, &py, 4);
                at += kObjectBytes;
            }
            for (; pass <= kPasses; ++pass)
                setGuest32(rdram, file + 8u + 4u * pass, at);
            // Room for as many objects in the list the game sorts.
            setGuest32(rdram, s + 0x3034u, kSortedBase);
            if (tilesLog())
            {
                // How far the camera already is inside: what loading took.
                float eye[2];
                std::memcpy(eye, rdram + 0x0043BC20u, sizeof(eye));
                std::fprintf(stderr, "[tiles] camera %.1f,%.1f from the middle, %.1f inside the edge\n", eye[0] - hexagon->midX, eye[1] - hexagon->midY,
                             std::min(50.0f - std::abs(eye[0] - hexagon->midX), 43.3f - std::abs(eye[1] - hexagon->midY)));
                std::fprintf(stderr, "[tiles] hexagon %u,%u: %zu objects instead of %zu, %zu models and textures, display lists %u KB (%u KB used), %.2f ms\n", x, y,
                             objects.size(), hexagon->objects.size(), ids.size(), guest32(rdram, s + 0x35Cu) >> 10, (g_nextList - kListBase) >> 10,
                             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            }
        }

        // The game forgets a model of the old hexagon if its table still has
        // that hexagon's copy. Ours are the same copy for all of them, so give
        // it another address for the ones the new hexagon needs.
        void separateOldHexagon(uint8_t *rdram, uint32_t s)
        {
            const uint32_t shown = guest32(rdram, s + 0x24u), old = guest32(rdram, s + 0x54u);
            if (shown == guest32(rdram, s + 0x28u) || old == guest32(rdram, s + 0x58u) || !guestPointer(shown) || !guestPointer(old))
                return;
            const uint32_t shownFile = guest32(rdram, shown), oldFile = guest32(rdram, old);
            if (!guestPointer(shownFile) || !guestPointer(oldFile))
                return;
            const uint32_t shownIds = guest32(rdram, shownFile) & PS2_RAM_MASK, oldIds = guest32(rdram, oldFile) & PS2_RAM_MASK;
            const auto ours = [](uint32_t at) { return at >= kSlotBase && at < kSortedBase; };
            if (!ours(shownIds) || !ours(oldIds) || shownIds == oldIds)
                return;
            std::unordered_map<uint32_t, uint32_t> needed;
            for (uint32_t i = 0, n = load16(rdram + ((shownFile + 4u) & PS2_RAM_MASK)); i < n; ++i)
                needed.emplace(guest32(rdram, shownIds + 8u * i), guest32(rdram, shownIds + 8u * i + 4u));
            for (uint32_t i = 0, n = load16(rdram + ((oldFile + 4u) & PS2_RAM_MASK)); i < n; ++i)
            {
                const auto found = needed.find(guest32(rdram, oldIds + 8u * i));
                if (found != needed.end() && found->second == guest32(rdram, oldIds + 8u * i + 4u))
                    setGuest32(rdram, oldIds + 8u * i + 4u, 0xFFFFFFFFu);
            }
        }

        bool ourList(uint32_t address)
        {
            return address >= kListBase && address < PS2_RAM_SIZE;
        }

        PS2Runtime::RecompiledFunction g_origAllocate = nullptr, g_origFree = nullptr, g_origSize = nullptr;

        void allocate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t returnTo = getRegU32(ctx, 31);
            if (returnTo == 0x00203520u || returnTo == 0x00203698u)
                if (const uint32_t list = tileRings() > 0 ? allocateList(rdram, getRegU32(ctx, 5)) : 0u)
                {
                    setReturnU32(ctx, list);
                    ctx->pc = returnTo;
                    return;
                }
            g_origAllocate(rdram, ctx, runtime);
        }

        void release(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t list = getRegU32(ctx, 5);
            if (!ourList(list))
                return g_origFree(rdram, ctx, runtime);
            g_freeLists[guest32(rdram, list - 16u)].push_back(list - 16u);
            ctx->pc = getRegU32(ctx, 31);
        }

        void sizeOf(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t list = getRegU32(ctx, 5);
            if (!ourList(list))
                return g_origSize(rdram, ctx, runtime);
            setReturnU32(ctx, guest32(rdram, list - 16u));
            ctx->pc = getRegU32(ctx, 31);
        }

        PS2Runtime::RecompiledFunction g_origShowHexagon = nullptr, g_origForgetHexagon = nullptr;

        void showHexagon(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            enlargeHexagon(rdram, getRegU32(ctx, 4));
            g_origShowHexagon(rdram, ctx, runtime);
        }

        void forgetHexagon(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            separateOldHexagon(rdram, getRegU32(ctx, 4));
            g_origForgetHexagon(rdram, ctx, runtime);
        }
    }

    namespace
    {
        PS2Runtime::RecompiledFunction g_origUpdateHexagons = nullptr;

        // Once a frame the game takes 0x20 off the fade's s+0x4C, from 0x1DF
        // until it is -1 (above 0xFF the new hexagon fades in, below it the old
        // one out). Here less, so that it takes fadeFrames().
        void updateHexagons(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static int s_written = 0;
            static float s_exact = 0.0f;
            const uint32_t fade = getRegU32(ctx, 4) + 0x4Cu;
            const int now = static_cast<int32_t>(guest32(rdram, fade)), frames = fadeFrames();
            if (now > 0 && frames > 15)
            {
                // Not what this left: a new fade, or one turned around.
                if (now != s_written)
                    s_exact = static_cast<float>(now);
                s_exact -= 480.0f / static_cast<float>(frames);
                s_written = s_exact > 0.5f ? static_cast<int>(s_exact) : -1;
                setGuest32(rdram, fade, static_cast<uint32_t>(s_written + 0x20));
            }
            g_origUpdateHexagons(rdram, ctx, runtime);
        }
    }

    void lcsTilesInstall(PS2Runtime &runtime)
    {
        if constexpr (PS2_RAM_SIZE == PS2_GUEST_RAM_SIZE)
            return;
        g_origShowHexagon = runtime.lookupFunction(0x001FF9E0u);
        g_origForgetHexagon = runtime.lookupFunction(0x001FF130u);
        g_origAllocate = runtime.lookupFunction(0x00150478u);
        g_origFree = runtime.lookupFunction(0x00150740u);
        g_origSize = runtime.lookupFunction(0x0014F538u);
        if (g_origShowHexagon && g_origForgetHexagon && g_origAllocate && g_origFree && g_origSize)
        {
            runtime.replaceFunction(0x00150478u, &allocate);
            runtime.replaceFunction(0x00150740u, &release);
            runtime.replaceFunction(0x0014F538u, &sizeOf);
            runtime.replaceFunction(0x001FF9E0u, &showHexagon);
            runtime.replaceFunction(0x001FF130u, &forgetHexagon);
            if ((g_origUpdateHexagons = runtime.lookupFunction(0x001FE5F0u)))
                runtime.replaceFunction(0x001FE5F0u, &updateHexagons);
        }
    }

    // ---- Room for a frame's drawing (both games) ------------------------------
    // The games collect what a frame draws in one of two buffers of 0xE6670
    // bytes, this + 0x20 + 0xE6670 * n: the DMA chain grows up from its start
    // (this + 0x18), matrices and the like grow down from its end (+ 0x1C).
    // Nothing checks whether they meet. With the longer view distances they do
    // ("High fidelity" in the alley of LCS's "Bone Voyeur!"): the chain then
    // runs over whatever follows the second buffer, in LCS the callbacks of the
    // VBlank interrupt. So the buffers are above the game's 32 MB, 4 MB each.
    //
    //   begin: picks the buffer of the frame (n = frame & 1, kept in + 0x14, which
    //          is -1 before) and sets both ends.
    //   send(start, end): called at the end of the frame, where the start is worked
    //          out again from n, with the return address below.
    namespace
    {
        uint32_t g_drawSendReturn = 0u;
        PS2Runtime::RecompiledFunction g_origBeginDraw = nullptr, g_origSendDraw = nullptr;
        uint32_t g_drawStream = 0u;

        void beginDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t stream = getRegU32(ctx, 4);
            const bool begins = guest32(rdram, stream + 0x14u) == 0xFFFFFFFFu;
            g_origBeginDraw(rdram, ctx, runtime);
            if (!begins)
                return;
            const uint32_t start = kDrawBase + (guest32(rdram, stream + 0x14u) & 1u) * kDrawBytes;
            setGuest32(rdram, stream + 0x18u, start);
            setGuest32(rdram, stream + 0x1Cu, start + kDrawBytes);
            g_drawStream = stream;
        }

        void sendDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t end = getRegU32(ctx, 5);
            if (getRegU32(ctx, 31) == g_drawSendReturn && end >= kDrawBase && end < kListBase)
            {
                const uint32_t start = kDrawBase + (end - kDrawBase) / kDrawBytes * kDrawBytes;
                SET_GPR_U32(ctx, 4, start);
                // PS2X_DRAW_BUFFER_LOG=1: each new largest use (the games' own size is 922 KB).
                if (static const bool s_log = std::getenv("PS2X_DRAW_BUFFER_LOG") != nullptr; s_log)
                {
                    static uint32_t s_most = 0u;
                    const uint32_t up = end - start, down = start + kDrawBytes - guest32(rdram, g_drawStream + 0x1Cu);
                    if (up + down > s_most + 0x2000u)
                    {
                        s_most = up + down;
                        std::fprintf(stderr, "[draw] buffer: %u KB of %u KB (%u up, %u down)\n", s_most >> 10, kDrawBytes >> 10, up >> 10, down >> 10);
                    }
                }
            }
            g_origSendDraw(rdram, ctx, runtime);
        }
    }

    void storiesDrawBuffersInstall(PS2Runtime &runtime, uint32_t begin, uint32_t send, uint32_t sendReturn)
    {
        // PS2X_DRAW_BUFFER=0: the games' own buffers (tests).
        const char *const env = std::getenv("PS2X_DRAW_BUFFER");
        if (PS2_RAM_SIZE == PS2_GUEST_RAM_SIZE || (env != nullptr && *env == '0'))
            return;
        g_origBeginDraw = runtime.lookupFunction(begin);
        g_origSendDraw = runtime.lookupFunction(send);
        if (!g_origBeginDraw || !g_origSendDraw)
            return;
        g_drawSendReturn = sendReturn;
        runtime.replaceFunction(begin, &beginDraw);
        runtime.replaceFunction(send, &sendDraw);
    }
}
