// Motion aiming: the turn of a PlayStation controller, as camera angles.
//
// Linux: the kernel's hid-playstation driver gives the DualSense and DualShock 4
// a second event node for the motion sensors, with the pad's own ids, already
// calibrated and in physical units (EVIOCGABS resolution: units per deg/s and
// per g). Other systems have no reader yet; ps2GyroSupported() says so.
#include "runtime/ps2_pad.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

void Ps2GyroFilter::sample(const float gyro[3], const float accel[3], float seconds)
{
    if (!(seconds > 0.0f) || seconds > 0.1f)
        return; // the first sample, or a gap
    // Drift: a pad that lies still for a second shows its sensors' rest value.
    for (int i = 0; i < 3; ++i)
    {
        m_low[i] = m_time > 0.0f ? std::min(m_low[i], gyro[i]) : gyro[i];
        m_high[i] = m_time > 0.0f ? std::max(m_high[i], gyro[i]) : gyro[i];
        m_sum[i] = (m_time > 0.0f ? m_sum[i] : 0.0f) + gyro[i] * seconds;
    }
    m_time += seconds;
    if (m_time >= 1.0f)
    {
        bool still = true;
        for (int i = 0; i < 3; ++i)
            still = still && m_high[i] - m_low[i] < 1.5f && std::fabs(m_sum[i] / m_time) < 2.0f;
        if (still)
            for (int i = 0; i < 3; ++i)
                m_rest[i] = m_sum[i] / m_time;
        m_time = 0.0f;
    }
    // Which way is up, from gravity, slowly: shaking is no change of it.
    const float length = std::sqrt(accel[0] * accel[0] + accel[1] * accel[1] + accel[2] * accel[2]);
    if (length > 0.5f && length < 1.5f)
    {
        const float part = m_upKnown ? std::min(1.0f, seconds * 5.0f) : 1.0f;
        for (int i = 0; i < 3; ++i)
            m_up[i] += (accel[i] / length - m_up[i]) * part;
        m_upKnown = true;
    }
    // x: the pad's right, y: out of its face, z: towards the player; turns are
    // counter-clockwise about them. Turning the pad left and right mixes y and
    // z, by how far it is tilted; gravity says which way round.
    const float x = gyro[0] - m_rest[0], y = gyro[1] - m_rest[1], z = gyro[2] - m_rest[2];
    const float level = y * m_up[1] + z * m_up[2];
    const float left = std::copysign(std::min(std::fabs(level) * 1.41f, std::sqrt(y * y + z * z)), level);
    // The tremor of a hand holding still moves nothing much.
    const float speed = std::sqrt(left * left + x * x), steady = std::min(1.0f, speed / 1.5f);
    constexpr float kRadians = 0.01745329f;
    m_right -= left * steady * seconds * kRadians;
    m_lift += x * steady * seconds * kRadians;
}

void Ps2GyroFilter::take(float &right, float &up)
{
    right = m_right, up = m_lift;
    m_right = m_lift = 0.0f;
}

#if defined(__linux__)
namespace
{
    int g_fd = -1;
    std::string g_guid; // the pad g_fd belongs to
    int g_tries = 0;
    std::chrono::steady_clock::time_point g_nextTry{};
    float g_scale[6] = {}; // per unit: g for the accelerometer, deg/s for the gyro
    float g_axis[6] = {};  // ABS_X..ABS_RZ
    uint32_t g_stamp = 0, g_lastStamp = 0;
    bool g_stamped = false;
    Ps2GyroFilter g_filter;

    void closeNode()
    {
        if (g_fd >= 0)
            ::close(g_fd);
        g_fd = -1;
        g_stamped = false;
        g_filter = Ps2GyroFilter{};
    }

    bool sonyPad(const char *guid)
    {
        unsigned low = 0, high = 0;
        return guid != nullptr && std::strlen(guid) == 32 && std::sscanf(guid + 8, "%2x%2x", &low, &high) == 2 &&
               (low | (high << 8)) == 0x054cu;
    }

    bool openNode(const std::string &guid)
    {
        unsigned b[16]{};
        for (int i = 0; i < 16; ++i)
            if (std::sscanf(guid.c_str() + i * 2, "%2x", &b[i]) != 1)
                return false;
        DIR *dir = opendir("/dev/input");
        if (dir == nullptr)
            return false;
        for (dirent *entry = readdir(dir); entry != nullptr && g_fd < 0; entry = readdir(dir))
        {
            if (std::strncmp(entry->d_name, "event", 5) != 0)
                continue;
            const int fd = ::open((std::string("/dev/input/") + entry->d_name).c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0)
                continue;
            struct input_id id{};
            unsigned char props[(INPUT_PROP_CNT + 7) / 8]{};
            bool ok = ioctl(fd, EVIOCGID, &id) == 0 && ioctl(fd, EVIOCGPROP(sizeof(props)), props) >= 0 &&
                      (props[INPUT_PROP_ACCELEROMETER / 8] & (1 << (INPUT_PROP_ACCELEROMETER % 8))) != 0 &&
                      id.bustype == (b[0] | (b[1] << 8)) && id.vendor == (b[4] | (b[5] << 8)) &&
                      id.product == (b[8] | (b[9] << 8));
            for (int axis = 0; axis < 6 && ok; ++axis)
            {
                struct input_absinfo info{};
                ok = ioctl(fd, EVIOCGABS(axis), &info) == 0 && info.resolution > 0;
                if (ok)
                {
                    g_scale[axis] = 1.0f / static_cast<float>(info.resolution);
                    g_axis[axis] = static_cast<float>(info.value) * g_scale[axis];
                }
            }
            if (ok)
                g_fd = fd;
            else
                ::close(fd);
        }
        closedir(dir);
        return g_fd >= 0;
    }
}

bool ps2GyroSupported() { return true; }

bool ps2GyroRead(int pad, float &right, float &up)
{
    right = up = 0.0f;
    const char *guid = pad >= 0 ? glfwGetJoystickGUID(pad) : nullptr;
    if (!sonyPad(guid))
    {
        closeNode();
        g_guid.clear();
        return false;
    }
    if (g_guid != guid)
    {
        closeNode();
        g_guid = guid;
        g_tries = 0;
        g_nextTry = {};
    }
    if (g_fd < 0)
    {
        // Looking through /dev/input takes a moment: not every frame, not forever.
        const auto now = std::chrono::steady_clock::now();
        if (g_tries >= 5 || now < g_nextTry)
            return false;
        ++g_tries;
        g_nextTry = now + std::chrono::seconds(2);
        const bool found = openNode(g_guid);
        std::fprintf(stderr, "[gyro] motion sensors of the controller %s\n", found ? "found" : "not found");
        return found;
    }
    struct input_event events[64];
    for (;;)
    {
        const ssize_t got = ::read(g_fd, events, sizeof(events));
        if (got < 0 && errno == ENODEV)
        {
            closeNode(); // unplugged; looked for again
            g_tries = 0;
            return false;
        }
        if (got < static_cast<ssize_t>(sizeof(events[0])))
            break;
        for (size_t i = 0; i < static_cast<size_t>(got) / sizeof(events[0]); ++i)
        {
            const input_event &e = events[i];
            if (e.type == EV_ABS && e.code < 6)
                g_axis[e.code] = static_cast<float>(e.value) * g_scale[e.code];
            else if (e.type == EV_MSC && e.code == MSC_TIMESTAMP)
                g_stamp = static_cast<uint32_t>(e.value); // the pad's own clock, microseconds
            else if (e.type == EV_SYN && e.code == SYN_REPORT)
            {
                const float seconds = g_stamped ? static_cast<float>(g_stamp - g_lastStamp) * 1.0e-6f : 0.0f;
                g_lastStamp = g_stamp;
                g_stamped = true;
                g_filter.sample(g_axis + 3, g_axis, seconds);
            }
        }
    }
    g_filter.take(right, up);
    return true;
}
#else
bool ps2GyroSupported() { return false; }
bool ps2GyroRead(int, float &right, float &up)
{
    right = up = 0.0f;
    return false;
}
#endif
