// See ps2_vif1_inbetween.h.
#include "ps2_vif1_inbetween.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
    // The engine's programs that take what is wanted here, by address, and where
    // in VU1 memory (in quadwords) they take it from. Both games send the same.
    constexpr uint32_t kViewProgram = 0x418u;       // the view matrix has changed
    constexpr uint32_t kProjectionProgram = 0x478u; // the projection or the viewport has
    constexpr uint32_t kObjectProgram = 0x1E0u;     // an object's world matrix, at TOP
    constexpr uint32_t kBonesProgram = 0x2B50u;     // how many bones at TOP, their world matrices after it
    constexpr uint32_t kViewAt = 0x04u, kProjectionAt = 0x08u, kViewportAt = 0x0Cu, kCameraPlaceAt = 0x20u;
    constexpr uint32_t kMaxBones = 64u;

    // Nothing in the world moves faster than this per VBlank (90 m/s): further
    // away it is another object, or it was put there.
    constexpr double kMaxStep = 1.5;
    // The same mesh somewhere else can be another copy of it: one goes out of
    // sight as the other comes into it. What really moves goes on much as it
    // did, and what stood still starts slowly.
    constexpr double kMaxChange = 0.25;         // of the step, per VBlank
    constexpr double kMinCosine = 0.85;         // of the turn of what stood still
    constexpr double kMinSpin = 0.1;            // per VBlank, in radians: from here on it matters what it turns about
    constexpr double kMaxCentre = 2.0;          // of that from the object's place
    constexpr double kMaxTurn = 0.6;            // of the camera per VBlank, in radians: beyond it, a cut
    constexpr double kMaxCameraStep = 3.0;      // per VBlank
    constexpr double kMinShift = 20.0;          // of the point the places are counted from

    const float *quadword(const uint8_t *data, uint32_t at)
    {
        return reinterpret_cast<const float *>(data + (at & 0x3FFu) * 16u);
    }

    bool finite(const float *v, uint32_t count)
    {
        for (uint32_t i = 0; i < count; ++i)
            if (!std::isfinite(v[i]) || std::fabs(v[i]) > 1.0e7f)
                return false;
        return true;
    }

    void multiply3(const double *a, const double *b, double *out)
    {
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                out[i * 3 + j] = a[i * 3] * b[j] + a[i * 3 + 1] * b[3 + j] + a[i * 3 + 2] * b[6 + j];
    }

    // a transposed (its inverse, for a rotation) times b.
    void multiplyTransposed3(const double *a, const double *b, double *out)
    {
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                out[i * 3 + j] = a[i] * b[j] + a[3 + i] * b[3 + j] + a[6 + i] * b[6 + j];
    }

    // The rotation's axis times its angle.
    void rotationVector(const double *r, double *v)
    {
        const double x = r[5] - r[7], y = r[6] - r[2], z = r[1] - r[3];
        const double sine = 0.5 * std::sqrt(x * x + y * y + z * z), cosine = 0.5 * (r[0] + r[4] + r[8] - 1.0);
        const double angle = std::atan2(sine, cosine);
        if (sine > 1e-9)
        {
            const double s = 0.5 * angle / sine;
            v[0] = x * s, v[1] = y * s, v[2] = z * s;
            return;
        }
        v[0] = v[1] = v[2] = 0.0;
        if (cosine < 0.0) // half a turn: the axis is in the symmetric part
            for (int i = 0; i < 3; ++i)
                v[i] = std::sqrt(std::max(0.0, 0.5 * (r[i * 4] + 1.0))) * angle;
    }

    void rotation(const double *v, double *r)
    {
        const double angle = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        double x = 0.0, y = 0.0, z = 0.0;
        if (angle > 1e-12)
            x = v[0] / angle, y = v[1] / angle, z = v[2] / angle;
        const double s = std::sin(angle), c = std::cos(angle), d = 1.0 - c;
        r[0] = c + x * x * d, r[1] = x * y * d + z * s, r[2] = x * z * d - y * s;
        r[3] = x * y * d - z * s, r[4] = c + y * y * d, r[5] = y * z * d + x * s;
        r[6] = x * z * d + y * s, r[7] = y * z * d - x * s, r[8] = c + z * z * d;
    }

    void multiply4(const double *a, const double *b, double *out)
    {
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
            {
                double sum = 0.0;
                for (int k = 0; k < 4; ++k)
                    sum += a[i * 4 + k] * b[k * 4 + j];
                out[i * 4 + j] = sum;
            }
    }

    bool invert4(const double *m, double *out)
    {
        double a[4][8];
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 8; ++j)
                a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i ? 1.0 : 0.0);
        for (int c = 0; c < 4; ++c)
        {
            int pivot = c;
            for (int i = c + 1; i < 4; ++i)
                if (std::fabs(a[i][c]) > std::fabs(a[pivot][c]))
                    pivot = i;
            if (!(std::fabs(a[pivot][c]) > 1e-30))
                return false;
            std::swap_ranges(a[c], a[c] + 8, a[pivot]);
            const double scale = 1.0 / a[c][c];
            for (double &v : a[c])
                v *= scale;
            for (int i = 0; i < 4; ++i)
            {
                if (i == c)
                    continue;
                const double f = a[i][c];
                for (int j = 0; j < 8; ++j)
                    a[i][j] -= f * a[c][j];
            }
        }
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                out[i * 4 + j] = a[i][4 + j];
        return true;
    }

    // Rows of a matrix as a rotation and their lengths. False: it has a shear or
    // is flat, and is no rotation.
    bool rotationOf(const float *m, double *r, double *lengths)
    {
        for (int i = 0; i < 3; ++i)
        {
            const double x = m[i * 4], y = m[i * 4 + 1], z = m[i * 4 + 2], length = std::sqrt(x * x + y * y + z * z);
            if (!(length > 1e-6))
                return false;
            lengths[i] = length;
            r[i * 3] = x / length, r[i * 3 + 1] = y / length, r[i * 3 + 2] = z / length;
        }
        for (int i = 0; i < 3; ++i)
        {
            const double *a = r + i * 3, *b = r + (i + 1) % 3 * 3;
            if (std::fabs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) > 0.02)
                return false;
        }
        return true;
    }

    double determinant3(const double *r)
    {
        return r[0] * (r[4] * r[8] - r[5] * r[7]) - r[1] * (r[3] * r[8] - r[5] * r[6]) + r[2] * (r[3] * r[7] - r[4] * r[6]);
    }

    uint64_t hashMatrix(const float *m) { return XXH3_64bits(m, 64u); }
}

void Vif1InBetween::between(const float *a, const float *b, double f, float *out, const double *centre)
{
    double ra[9], rb[9], la[3], lb[3];
    if (rotationOf(a, ra, la) && rotationOf(b, rb, lb) && determinant3(ra) * determinant3(rb) > 0.0)
    {
        // From b back, so that a picture near b is as exact as b. The turn is
        // the one a wheel's own axis makes: before the matrix, not after it.
        double turn[9], v[3], part[9], r[9];
        for (int i = 0; i < 3; ++i) // rb * ra transposed
            for (int j = 0; j < 3; ++j)
                turn[i * 3 + j] = ra[i * 3] * rb[j * 3] + ra[i * 3 + 1] * rb[j * 3 + 1] + ra[i * 3 + 2] * rb[j * 3 + 2];
        rotationVector(turn, v);
        for (double &c : v)
            c *= 1.0 - f;
        rotation(v, part);
        multiply3(part, rb, r);
        for (int i = 0; i < 3; ++i)
        {
            const double length = lb[i] + (la[i] - lb[i]) * (1.0 - f);
            for (int j = 0; j < 3; ++j)
                out[i * 4 + j] = static_cast<float>(r[i * 3 + j] * length);
            out[i * 4 + 3] = b[i * 4 + 3];
        }
    }
    else
        for (int i = 0; i < 12; ++i)
            out[i] = static_cast<float>(b[i] + (static_cast<double>(a[i]) - b[i]) * (1.0 - f));
    for (int i = 12; i < 15; ++i)
    {
        double place = b[i] + (static_cast<double>(a[i]) - b[i]) * (1.0 - f);
        if (centre != nullptr)
            for (int j = 0; j < 3; ++j) // that of the centre, and from there back
                place += centre[j] * (b[j * 4 + i - 12] + (static_cast<double>(a[j * 4 + i - 12]) - b[j * 4 + i - 12]) * (1.0 - f) -
                                      out[j * 4 + i - 12]);
        out[i] = static_cast<float>(place);
    }
    out[15] = b[15];
}

void Vif1InBetween::Picture::clear()
{
    cameras.clear();
    objects.clear();
    bones.clear();
    places.clear();
    meshes.clear();
}

uint32_t Vif1InBetween::dropBroken(uint8_t *packet, uint32_t size)
{
    constexpr uint32_t kSt = 2u, kXyzf2 = 4u, kXyz2 = 5u, kNoDraw = 1u << 15; // bit 111 of the quadword
    uint32_t dropped = 0;
    for (uint32_t at = 0; at + 16u <= size;)
    {
        uint64_t tag, registers;
        std::memcpy(&tag, packet + at, 8u);
        std::memcpy(&registers, packet + at + 8u, 8u);
        at += 16u;
        const uint32_t loops = static_cast<uint32_t>(tag & 0x7FFFu);
        const uint32_t each = ((tag >> 60) & 15u) != 0u ? static_cast<uint32_t>(tag >> 60) : 16u;
        if (((tag >> 58) & 3u) != 0u) // packed is all that the programs send
            return dropped;
        // Copies of the picture are sprites, and theirs have something else above
        // the 16 bits that count.
        const bool sprites = ((tag >> 46) & 1u) != 0u && ((tag >> 47) & 7u) == 6u;
        bool behind = false;
        uint32_t without = 0; // corners left that no triangle may end at
        for (uint32_t loop = 0; loop < loops; ++loop)
            for (uint32_t r = 0; r < each && at + 16u <= size; ++r, at += 16u)
            {
                const uint32_t what = static_cast<uint32_t>(registers >> (r * 4u)) & 15u;
                if (what == kSt)
                {
                    float q;
                    std::memcpy(&q, packet + at + 8u, 4u);
                    behind = !(q > 0.0f);
                }
                else if (what == kXyzf2 || what == kXyz2)
                {
                    uint32_t word[4];
                    std::memcpy(word, packet + at, 16u);
                    if (!sprites && (behind || ((word[0] | word[1]) >> 16) != 0u))
                        without = 3u;
                    if (without == 0u)
                        continue;
                    --without;
                    dropped += (word[3] & kNoDraw) == 0u ? 1u : 0u;
                    word[3] |= kNoDraw;
                    std::memcpy(packet + at + 12u, &word[3], 4u);
                }
            }
        if (((tag >> 15) & 1u) != 0u)
            break; // its last tag
    }
    return dropped;
}

unsigned Vif1InBetween::times(double span, double show, double step, unsigned most, float *fractions)
{
    most = std::min(most, kMaxPictures);
    unsigned count = 0;
    if (step > 0.0 && step < 0.99 * span && span <= 4.0) // a refresh or more in between
    {
        const double near = 0.15 * step; // as good as the game's own picture
        for (double at = show + std::ceil((near - show) / step) * step; at < span - near; at += step, ++count)
            if (count < most)
                fractions[count] = static_cast<float>(at / span);
        if (count == 0u) // none at all would make the next picture one without a last one
            fractions[count++] = 0.5f;
        if (count <= most)
            return count;
        const long refreshes = std::lround(span / step);
        for (unsigned parts = most + 1u; parts > 1u; --parts)
            if (refreshes % static_cast<long>(parts) == 0)
            {
                most = parts - 1u;
                break;
            }
    }
    for (count = 0; count < most; ++count)
        fractions[count] = static_cast<float>(count + 1u) / static_cast<float>(most + 1u);
    return count;
}

void Vif1InBetween::begin(unsigned count, const float *fractions, double vblanks)
{
    m_count = std::min(count, kMaxPictures);
    for (unsigned k = 0; k < m_count; ++k)
        m_fractions[k] = std::clamp(fractions[k], 0.0f, 1.0f);
    m_vblanks = std::clamp(vblanks, 1.0, 6.0);
    m_viewMoves = false;
    m_viewCut = true;
    m_shift = {};
    for (Vif1ScreenMotion &motion : m_motion)
        motion = {};
}

void Vif1InBetween::forget()
{
    m_now.clear();
    m_last.clear();
}

bool Vif1InBetween::finish()
{
    // A stream without a camera (a part of a picture, a menu) is not a picture.
    if (m_now.cameras.empty())
        return false;
    ++m_stats.pictures;
    // A picture begins with the camera the one before ended with. Kept, it
    // could be taken for the place this picture was seen from.
    if (m_now.cameras.size() > 1u && !m_last.cameras.empty() &&
        std::memcmp(&m_now.cameras.front(), &m_last.cameras.back(), sizeof(Camera)) == 0)
        m_now.cameras.erase(m_now.cameras.begin());
    std::swap(m_now, m_last);
    m_now.clear();
    return !m_viewCut;
}

namespace
{
    // Reads on from a command over the stretches of the stream. (A model that is
    // sent more than once in a picture is a stretch of its own, often with its
    // command in the one before.)
    struct StreamReader
    {
        const uint8_t *at, *end;
        const Vif1Stretch *next, *last;

        bool take(uint8_t *to, uint64_t bytes) // to: null to pass over them
        {
            while (bytes != 0u)
            {
                if (at == end)
                {
                    if (next == last)
                        return false;
                    at = next->data;
                    end = at + next->size;
                    ++next;
                    continue;
                }
                const size_t part = static_cast<size_t>(std::min<uint64_t>(bytes, static_cast<uint64_t>(end - at)));
                if (to != nullptr)
                {
                    std::memcpy(to, at, part);
                    to += part;
                }
                at += part;
                bytes -= part;
            }
            return true;
        }
    };
}

// The object's own vertices, by the first bytes of the first piece after the
// program: the same for the same mesh in every picture. (objectsBefore: set-ups
// of an object to pass on the way there.)
uint64_t Vif1InBetween::meshKey(const Place &place, unsigned objectsBefore)
{
    if (place.command == nullptr)
        return 0u;
    uint32_t cycle = 0x101u;
    StreamReader stream{place.command + 4, place.stretch->data + place.stretch->size, place.stretch + 1, place.end};
    for (int left = 200; left > 0; --left)
    {
        uint32_t code;
        if (!stream.take(reinterpret_cast<uint8_t *>(&code), 4u))
            return 0u;
        const uint32_t op = (code >> 24) & 0x7Fu, immediate = code & 0xFFFFu, num = (code >> 16) & 0xFFu, count = num ? num : 256u;
        uint64_t bytes = 0u;
        if (op == 0x01u)
            cycle = immediate;
        else if (op == 0x14u && (immediate * 8u == kObjectProgram || immediate * 8u == kViewProgram))
        {
            if (objectsBefore-- == 0u)
                return 0u;
        }
        else if (op == 0x20u)
            bytes = 4u;
        else if (op == 0x30u || op == 0x31u)
            bytes = 16u;
        else if (op == 0x4Au)
            bytes = count * 8u;
        else if (op == 0x50u || op == 0x51u)
            bytes = (immediate ? immediate : 65536u) * 16ull;
        else if ((op & 0x60u) == 0x60u)
        {
            const uint32_t vn = (op >> 2) & 3u, vl = op & 3u;
            const uint32_t bits = vl == 3u ? (vn == 3u ? 16u : (vn + 1u) * 16u) : (vn + 1u) * (32u >> vl);
            const uint32_t cl = (cycle & 0xFFu) ? (cycle & 0xFFu) : 1u, wl = (cycle >> 8) ? (cycle >> 8) : 1u;
            const uint32_t source = cl < wl ? count / wl * cl + std::min(count % wl, cl) : count;
            bytes = (source * ((bits + 7u) / 8u) + 3u) & ~3u;
            if (vn == 2u) // V3: vertices
            {
                uint8_t first[96];
                const size_t size = std::min<size_t>(bytes, sizeof first);
                return stream.take(first, size) ? XXH3_64bits_withSeed(first, size, count) | 1u : 0u;
            }
        }
        if (!stream.take(nullptr, bytes))
            return 0u;
    }
    return 0u;
}

void Vif1InBetween::beforeProgram(uint32_t startPC, uint32_t top, const uint8_t *data, const Place &place,
                                  std::vector<Patch> &patches, std::array<std::vector<float>, kMaxPictures> &values)
{
    switch (startPC)
    {
    case kViewProgram:
        camera(data, patches, values);
        screen(data);
        break;
    case kProjectionProgram:
        screen(data);
        break;
    case kObjectProgram:
        object(quadword(data, top), meshKey(place, 0u), top, 0u, patches, values);
        break;
    case kBonesProgram:
    {
        uint32_t bones = 0;
        std::memcpy(&bones, quadword(data, top), 4u);
        if (bones != 0u && bones <= kMaxBones && top + 1u + bones * 4u <= 1024u)
            object(quadword(data, top + 1u), meshKey(place, 1u), top + 1u, bones, patches, values);
        break;
    }
    default:
        break;
    }
}

void Vif1InBetween::camera(const uint8_t *data, std::vector<Patch> &patches, std::array<std::vector<float>, kMaxPictures> &values)
{
    const float *view = quadword(data, kViewAt), *place = quadword(data, kCameraPlaceAt);
    m_viewMoves = false;
    if (!finite(view, 16u) || !finite(place, 3u))
        return;
    Camera now;
    for (int i = 0; i < 3; ++i)
    {
        for (int j = 0; j < 3; ++j)
            now.r[i * 3 + j] = view[i * 4 + j];
        now.pos[i] = place[i];
    }
    // The last picture's camera nearest to it. (A picture may begin with the
    // camera of the one before: that one stands still.)
    const Camera *last = nullptr;
    double best = 1e30, turnVector[3] = {};
    for (const Camera &candidate : m_last.cameras)
    {
        double turn[9], v[3];
        multiplyTransposed3(candidate.r, now.r, turn);
        rotationVector(turn, v);
        const double angle = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        double distance = 0.0;
        for (int i = 0; i < 3; ++i)
            distance += (now.pos[i] - candidate.pos[i]) * (now.pos[i] - candidate.pos[i]);
        distance = std::sqrt(distance);
        const double apart = angle / kMaxTurn + distance / kMaxCameraStep;
        if (angle > kMaxTurn * m_vblanks || distance > kMaxCameraStep * m_vblanks || apart >= best)
            continue;
        best = apart;
        last = &candidate;
        std::copy(v, v + 3, turnVector);
    }
    // The games count from the middle of the part of the map the camera is in:
    // in the next part all places are others at once. It went on as before.
    double step[3] = {};
    if (last != nullptr)
        for (int i = 0; i < 3; ++i)
        {
            step[i] = now.pos[i] - last->pos[i];
            m_cameraStep[i] = step[i] / m_vblanks;
        }
    else
    {
        double nearest = 1e30;
        for (const Camera &candidate : m_last.cameras)
        {
            double turn[9], v[3], shift[3];
            multiplyTransposed3(candidate.r, now.r, turn);
            rotationVector(turn, v);
            const double angle = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            for (int i = 0; i < 3; ++i)
                shift[i] = now.pos[i] - candidate.pos[i] - m_cameraStep[i] * m_vblanks;
            const double distance = std::hypot(shift[0], shift[1]);
            if (angle > kMaxTurn * m_vblanks || distance < kMinShift || std::fabs(shift[2]) > kMaxCameraStep || distance >= nearest)
                continue;
            nearest = distance;
            last = &candidate;
            std::copy(v, v + 3, turnVector);
            m_shift = {shift[0], shift[1], 0.0};
            best = 1.0;
        }
        for (int i = 0; i < 3; ++i)
            step[i] = m_cameraStep[i] * m_vblanks;
    }
    m_now.cameras.push_back(now);
    m_viewCut = last == nullptr;
    if (last == nullptr)
    {
        if (!m_last.cameras.empty())
            ++m_stats.cuts;
        return;
    }
    if (best == 0.0)
        return;
    m_viewMoves = true;
    Patch matrix{0u, kViewAt, 4u, static_cast<uint32_t>(values[0].size())};
    Patch position{0u, kCameraPlaceAt, 1u, matrix.first + 16u};
    for (unsigned k = 0; k < m_count; ++k)
    {
        const double back = 1.0 - m_fractions[k];
        // This view to the one in between: turned back a part of the way, and
        // moved by what the camera still has to go.
        const double part[3] = {-turnVector[0] * back, -turnVector[1] * back, -turnVector[2] * back};
        double turned[9];
        rotation(part, turned);
        double r[9], pos[3];
        multiply3(now.r, turned, r);
        double way[3];
        for (int i = 0; i < 3; ++i)
        {
            pos[i] = now.pos[i] - step[i] * back;
            way[i] = now.pos[i] - pos[i];
        }
        std::array<double, 16> &motion = m_viewMotion[k];
        motion.fill(0.0);
        for (int i = 0; i < 3; ++i)
        {
            for (int j = 0; j < 3; ++j)
                motion[i * 4 + j] = turned[i * 3 + j];
            motion[12 + i] = way[0] * r[i] + way[1] * r[3 + i] + way[2] * r[6 + i];
        }
        motion[15] = 1.0;
        double exact[16], moved[16];
        for (int i = 0; i < 16; ++i)
            exact[i] = view[i];
        multiply4(exact, motion.data(), moved);
        std::vector<float> &out = values[k];
        for (int i = 0; i < 16; ++i)
            out.push_back(back == 0.0 ? view[i] : static_cast<float>(moved[i]));
        for (int i = 0; i < 3; ++i)
            out.push_back(back == 0.0 ? place[i] : static_cast<float>(pos[i]));
        out.push_back(place[3]);
    }
    patches.push_back(matrix);
    patches.push_back(position);
}

// What the last camera's motion does to a point already on the screen.
void Vif1InBetween::screen(const uint8_t *data)
{
    const float *projection = quadword(data, kProjectionAt), *viewport = quadword(data, kViewportAt);
    for (Vif1ScreenMotion &motion : m_motion)
        motion.moves = false;
    if (!m_viewMoves || !finite(projection, 16u) || !finite(viewport, 16u) || projection[11] == 0.0f)
        return;
    double p[16], v[16], toScreen[16], back[16];
    for (int i = 0; i < 16; ++i)
        p[i] = projection[i], v[i] = viewport[i];
    // The viewport's last column is a flag of the program's, not of the matrix.
    v[3] = v[7] = v[11] = 0.0;
    v[15] = 1.0;
    multiply4(p, v, toScreen);
    if (!invert4(toScreen, back))
        return;
    // z = far + near / w
    const double farZ = toScreen[10] / toScreen[11], nearZ = farZ + 20.0 * (toScreen[14] - farZ * toScreen[15]);
    if (!(farZ > 0.0) || !(nearZ > farZ))
        return;
    for (unsigned k = 0; k < m_count; ++k)
    {
        double part[16];
        multiply4(back, m_viewMotion[k].data(), part);
        multiply4(part, toScreen, m_motion[k].m);
        m_motion[k].farZ = farZ;
        m_motion[k].nearZ = nearZ;
        m_motion[k].hudZ = farZ + (nearZ - farZ) / 20.0;
        m_motion[k].moves = true;
    }
}

// The centre c goes straight on: what its place gained in speed since the last
// picture, and what it gained by the turn, cancel out.
//   step - last.step + c * (turn - last.turn) = 0
// `before` is what was known; the same if this turn says nothing.
const double *Vif1InBetween::learnCentre(uint64_t mesh, const float *matrix, const double *turn, const double *step,
                                         const Object &last, const double *before)
{
    double size = 0.0, change = 0.0;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
        {
            size += static_cast<double>(matrix[i * 4 + j]) * matrix[i * 4 + j];
            change += turn[i * 3 + j] * turn[i * 3 + j];
        }
    // Of a turn by t about one axis: 4/3 (1 - cos t) of the size.
    if (!(size > 0.0) || change / size * 0.75 < 1.0 - std::cos(kMinSpin))
        return before;
    if (m_centres.size() > 4096u) // other models by now
        m_centres.clear();
    Centre &centre = m_centres[mesh];
    double d[9], e[3];
    for (int i = 0; i < 9; ++i)
        d[i] = turn[i] - last.turn[i];
    for (int i = 0; i < 3; ++i)
        e[i] = step[i] - last.step[i];
    for (double &v : centre.a)
        v *= 0.95;
    for (double &v : centre.b)
        v *= 0.95;
    static constexpr int kRow[6] = {0, 0, 0, 1, 1, 2}, kColumn[6] = {0, 1, 2, 1, 2, 2};
    for (int n = 0; n < 6; ++n)
        for (int j = 0; j < 3; ++j)
            centre.a[n] += d[kRow[n] * 3 + j] * d[kColumn[n] * 3 + j];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            centre.b[i] -= d[i * 3 + j] * e[j];
    // Along the axis nothing can be told: a little towards the origin settles it.
    const double least = 0.002 * (centre.a[0] + centre.a[3] + centre.a[5]) + 1e-12;
    const double xx = centre.a[0] + least, xy = centre.a[1], xz = centre.a[2], yy = centre.a[3] + least, yz = centre.a[4],
                 zz = centre.a[5] + least;
    const double *b = centre.b;
    const double cx = yy * zz - yz * yz, cy = xz * yz - xy * zz, cz = xy * yz - xz * yy;
    const double determinant = xx * cx + xy * cy + xz * cz;
    centre.known = determinant > 0.0;
    if (!centre.known)
        return nullptr;
    centre.at[0] = (cx * b[0] + cy * b[1] + cz * b[2]) / determinant;
    centre.at[1] = (cy * b[0] + (xx * zz - xz * xz) * b[1] + (xy * xz - xx * yz) * b[2]) / determinant;
    centre.at[2] = (cz * b[0] + (xy * xz - xx * yz) * b[1] + (xx * yy - xy * xy) * b[2]) / determinant;
    double apart = 0.0;
    for (int j = 0; j < 3; ++j)
    {
        const double v = centre.at[0] * matrix[j] + centre.at[1] * matrix[4 + j] + centre.at[2] * matrix[8 + j];
        apart += v * v;
    }
    centre.known = apart <= kMaxCentre * kMaxCentre;
    return centre.known ? centre.at : nullptr;
}

void Vif1InBetween::object(const float *matrix, uint64_t mesh, uint32_t address, uint32_t bones, std::vector<Patch> &patches,
                           std::array<std::vector<float>, kMaxPictures> &values)
{
    const uint32_t matrices = std::max(bones, 1u);
    if (!finite(matrix, matrices * 16u))
        return;
    Object now;
    now.mesh = mesh ^ (bones != 0u ? 0x9E3779B97F4A7C15ull * bones : 0u);
    std::memcpy(now.m, matrix, 64u);
    now.bones = bones;
    if (bones != 0u)
    {
        now.firstBone = static_cast<uint32_t>(m_now.bones.size() / 16u);
        m_now.bones.insert(m_now.bones.end(), matrix, matrix + bones * 16u);
    }
    const uint64_t place = hashMatrix(matrix);
    ++m_now.places[place];

    Object *last = nullptr;
    std::array<double, 3> shift{};
    const double *centre = nullptr; // what it turns about, if not its place
    if (bones == 0u && mesh != 0u)
        if (const auto it = m_centres.find(now.mesh); it != m_centres.end() && it->second.known)
            centre = it->second.at;
    // How far the centre moved more than the place did, by a change of the matrix.
    const auto byTurn = [&](const auto &turn, int c)
    { return centre != nullptr ? centre[0] * turn[c] + centre[1] * turn[3 + c] + centre[2] * turn[6 + c] : 0.0; };
    // Most of the world stands still. (A person's bones are in the world, and the
    // object they belong to stands at its origin.)
    const bool still = bones == 0u && m_last.places.find(place) != m_last.places.end();
    if (!still && mesh != 0u)
        if (const auto it = m_last.meshes.find(now.mesh); it != m_last.meshes.end())
        {
            double best = 1e30;
            const auto search = [&](const std::array<double, 3> &from)
            {
                for (int32_t i = it->second; i >= 0; i = m_last.objects[static_cast<size_t>(i)].next)
                {
                    Object &candidate = m_last.objects[static_cast<size_t>(i)];
                    if (candidate.taken || candidate.bones != bones)
                        continue;
                    // Where it would be now if it went on as it did.
                    double step = 0.0, off = 0.0, turn[9];
                    if (centre != nullptr)
                        for (int c = 0; c < 9; ++c)
                            turn[c] = static_cast<double>(now.m[c / 3 * 4 + c % 3]) - candidate.m[c / 3 * 4 + c % 3];
                    for (int c = 0; c < 3; ++c)
                    {
                        const double d = static_cast<double>(now.m[12 + c]) - candidate.m[12 + c] - from[c] + byTurn(turn, c);
                        step += d * d;
                        const double change = d - (candidate.step[c] + byTurn(candidate.turn, c)) * m_vblanks;
                        off += change * change;
                    }
                    if (std::sqrt(step) > kMaxStep * m_vblanks || off >= best)
                        continue;
                    best = off;
                    last = &candidate;
                    shift = from;
                }
            };
            search({});
            if (last == nullptr && m_shift != std::array<double, 3>{})
                search(m_shift);
        }
    bool same = false;
    if (last != nullptr)
    {
        double change = 0.0, cosine = 0.0, size = 0.0, turn[9], step[3];
        for (int c = 0; c < 9; ++c)
        {
            turn[c] = (static_cast<double>(now.m[c / 3 * 4 + c % 3]) - last->m[c / 3 * 4 + c % 3]) / m_vblanks;
            now.turn[c] = static_cast<float>(turn[c]);
        }
        for (int c = 0; c < 3; ++c)
        {
            step[c] = (static_cast<double>(now.m[12 + c]) - last->m[12 + c] - shift[c]) / m_vblanks;
            const double gained = step[c] - last->step[c] + byTurn(turn, c) - byTurn(last->turn, c);
            change += gained * gained;
            now.step[c] = static_cast<float>(step[c]);
            for (int j = 0; j < 3; ++j)
            {
                cosine += static_cast<double>(now.m[c * 4 + j]) * last->m[c * 4 + j];
                size += static_cast<double>(last->m[c * 4 + j]) * last->m[c * 4 + j];
            }
        }
        // Trace of the turn: 1 + 2 cos.
        same = std::sqrt(change) <= kMaxChange &&
               (last->motion == Motion::Moving || size <= 0.0 || cosine / size * 3.0 >= 1.0 + 2.0 * kMinCosine);
        if (bones == 0u && last->motion == Motion::Moving)
            centre = learnCentre(now.mesh, now.m, turn, step, *last, centre);
        // Not yet: if it goes on like that in the next picture, it was moving.
        // (Its first picture says nothing about how it moves.)
        now.motion = Motion::Moving;
        last->taken = same || last->motion == Motion::New;
    }
    else
        now.motion = still ? Motion::Still : Motion::New;
    const int32_t index = static_cast<int32_t>(m_now.objects.size());
    if (const auto [it, fresh] = m_now.meshes.emplace(now.mesh, index); !fresh)
    {
        now.next = it->second;
        it->second = index;
    }
    m_now.objects.push_back(now);
    if (still)
    {
        ++m_stats.still;
        return;
    }
    if (!same)
    {
        m_stats.unmatchedBones += bones != 0u ? 1u : 0u;
        m_stats.unknown += mesh == 0u ? 1u : 0u;
        ++m_stats.unmatched;
        return;
    }
    ++(bones != 0u ? m_stats.bones : m_stats.moved);
    patches.push_back({0u, address, matrices * 4u, static_cast<uint32_t>(values[0].size())});
    const float *from = bones != 0u ? m_last.bones.data() + static_cast<size_t>(last->firstBone) * 16u : last->m;
    for (unsigned k = 0; k < m_count; ++k)
    {
        const size_t first = values[k].size();
        values[k].resize(first + matrices * 16u);
        for (uint32_t i = 0; i < matrices; ++i)
            if (m_fractions[k] == 1.0f)
                std::memcpy(&values[k][first + i * 16u], matrix + i * 16u, 64u);
            else
            {
                float start[16];
                std::memcpy(start, from + i * 16u, 64u);
                for (int c = 0; c < 3; ++c)
                    start[12 + c] = static_cast<float>(start[12 + c] + shift[c]);
                between(start, matrix + i * 16u, m_fractions[k], &values[k][first + i * 16u], centre);
            }
    }
}
