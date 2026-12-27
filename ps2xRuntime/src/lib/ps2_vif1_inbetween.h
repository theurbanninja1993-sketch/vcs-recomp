#pragma once
// The pictures between two of the game's own (frame interpolation above 60).
//
// The stories games send VU1 the camera, each object's place in the world and
// the bones of people apart from their vertices, a whole picture as one VIF1
// stream. So the same stream, with the camera and whatever moved put part of the
// way between the last picture and this one, is the picture in between: every
// triangle is transformed, lit and clipped as if the game had drawn it then.
//
// This class follows the streams (Vif1Parallel's front calls it before every
// set-up program) and says what to change in VU1 memory. Runs on the VIF1
// worker; nothing here touches the GS or the game.
#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

// Moves what the game's own processor put on the screen (clouds, lights, sun):
// it has a depth, so it can follow the camera. For row vectors: (x, y, z, 1) in
// GS coordinates times `m`, divided by the last.
struct Vif1ScreenMotion
{
    double m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    double farZ = 0.0;  // the depth of what is infinitely far
    double nearZ = 0.0; // nearer than this is not in the world (the HUD)
    double hudZ = 0.0;  // at a distance of exactly one: the weapon's icon in the HUD
    bool moves = false;
    double at = 0.0;    // how far the picture is from the last one (0) to this one (1)
    uint64_t tick = 0;  // the VBlank in which the game sent this one
};

// A stretch of a VIF1 stream, contiguous in memory.
struct Vif1Stretch
{
    const uint8_t *data;
    uint32_t size;
};

class Vif1InBetween
{
public:
    static constexpr unsigned kMaxPictures = 3;

    struct Patch
    {
        uint32_t program = 0;               // for the caller: before which program of a task
        uint32_t address = 0, qwords = 0;   // in VU1 data memory
        uint32_t first = 0;                 // of its floats in the picture's values
    };

    // The game's processor has only what reaches far off the screen, or behind the
    // camera, cut by VU1's program; the others' corners need no check. From
    // the camera in between one of those can reach that far: a corner outside
    // the GS's 4096 pixels comes in again on the other side, and its triangles
    // lie across the whole picture. They are not drawn. The number of corners.
    static uint32_t dropBroken(uint8_t *packet, uint32_t size);
    // The fractions for a picture `span` VBlanks after the last one: one for each
    // time (`show` from the last picture on, and every `step`) at which the
    // display shows something that is neither of the two. Without a step, or
    // with more than `most` such times, evenly apart, and if possible so that
    // each picture is shown for as many refreshes as the others.
    static unsigned times(double span, double show, double step, unsigned most, float *fractions);
    // A picture's stream begins. fractions[k]: how far picture k is from the last
    // picture (0) to this one (1). vblanks: how long since the last one.
    void begin(unsigned count, const float *fractions, double vblanks);
    // A command in the stream, and the stretch it is in.
    struct Place
    {
        const uint8_t *command = nullptr; // null: not known
        const Vif1Stretch *stretch = nullptr, *end = nullptr;
    };
    // Before a set-up program: `data` is VU1's memory, `place` its MSCAL. Adds
    // patches and, per picture, their floats.
    void beforeProgram(uint32_t startPC, uint32_t top, const uint8_t *data, const Place &place,
                       std::vector<Patch> &patches, std::array<std::vector<float>, kMaxPictures> &values);
    // The picture's stream is over. False: there is nothing between the last
    // picture and this one (the first, or the camera is somewhere else).
    bool finish();
    void forget(); // the next picture has no last one
    // As of the last camera seen.
    const Vif1ScreenMotion &screenMotion(unsigned picture) const { return m_motion[picture]; }

    struct Stats
    {
        uint64_t pictures = 0, cuts = 0, still = 0, moved = 0, unmatched = 0, bones = 0;
        uint64_t unmatchedBones = 0, unknown = 0; // of the unmatched: people; without a known mesh
    };
    const Stats &stats() const { return m_stats; }

    // A rigid motion part of the way from a to b (4x4, row vectors). `centre`: the
    // point of the object that goes straight on while it turns, in its own space
    // (null: its origin).
    static void between(const float *a, const float *b, double f, float *out, const double *centre = nullptr);

private:
    struct Camera
    {
        double r[9];   // world to view, row vectors: v = (p - pos) * r
        double pos[3];
    };
    enum class Motion : uint8_t
    {
        New,
        Still,
        Moving
    };
    struct Object
    {
        uint64_t mesh = 0;
        float m[16];
        float step[3] = {}; // how far it moved to get here, per VBlank
        float turn[9] = {}; // and how its matrix changed
        Motion motion = Motion::New;
        uint32_t bones = 0; // of m_bones, from firstBone; 0: a plain object
        uint32_t firstBone = 0;
        bool taken = false;
        int32_t next = -1; // with the same mesh
    };
    // What an object turns about, from how it moved in three pictures in a row:
    // the vertices of a bike's wheel are not counted from its hub, so its place
    // goes round the hub. The sums of a least squares fit, over time.
    struct Centre
    {
        double a[6] = {}, b[3] = {}; // xx xy xz yy yz zz
        double at[3] = {};
        bool known = false;
    };
    struct Picture
    {
        std::vector<Camera> cameras;
        std::vector<Object> objects;
        std::vector<float> bones; // 16 each
        std::unordered_map<uint64_t, uint32_t> places; // hash of the matrix: how many
        std::unordered_map<uint64_t, int32_t> meshes;  // first in `objects`
        void clear();
    };

    void camera(const uint8_t *data, std::vector<Patch> &patches, std::array<std::vector<float>, kMaxPictures> &values);
    void object(const float *matrix, uint64_t mesh, uint32_t address, uint32_t bones, std::vector<Patch> &patches,
                std::array<std::vector<float>, kMaxPictures> &values);
    void screen(const uint8_t *data);
    const double *learnCentre(uint64_t mesh, const float *matrix, const double *turn, const double *step, const Object &last,
                              const double *before);
    static uint64_t meshKey(const Place &place, unsigned objectsBefore);

    Picture m_now, m_last;
    std::unordered_map<uint64_t, Centre> m_centres; // by mesh
    unsigned m_count = 0;
    std::array<float, kMaxPictures> m_fractions{};
    double m_vblanks = 1.0;
    std::array<std::array<double, 16>, kMaxPictures> m_viewMotion{}; // of the last camera seen
    bool m_viewMoves = false;
    bool m_viewCut = false; // the last camera seen has no partner
    std::array<double, 3> m_cameraStep{}; // of the last one that had, per VBlank
    std::array<double, 3> m_shift{}; // from the last picture's places to this one's, besides what moved
    std::array<Vif1ScreenMotion, kMaxPictures> m_motion{};
    Stats m_stats;
};
