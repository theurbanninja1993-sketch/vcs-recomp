// Motion aiming: the turn of a PlayStation controller, as camera angles.
//
// Linux: the kernel's hid-playstation driver gives the DualSense and DualShock 4
// a second event node for the motion sensors, with the pad's own ids, already
// calibrated and in physical units (EVIOCGABS resolution: units per deg/s and
// per g).
//
// Windows: no driver offers them, so the pad's USB reports are read beside
// DirectInput, which has its own queue of them. Not over Bluetooth: there the
// sensors come only in a mode that DirectInput, and with it GLFW, cannot read.
//
// Other systems have no reader yet; ps2GyroSupported() says so.
#include "runtime/ps2_pad.h"
#include "runtime/ps2_pad_motion_report.h"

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
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <vector>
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

#if defined(__linux__) || defined(_WIN32)
namespace
{
    std::string g_guid; // the pad the open device belongs to
    int g_tries = 0;
    std::chrono::steady_clock::time_point g_nextTry{};
    Ps2GyroFilter g_filter;

    // Both systems have the pad's USB ids at the same places of GLFW's GUID.
    unsigned guidWord(const char *guid, int at)
    {
        unsigned low = 0, high = 0;
        return std::sscanf(guid + at, "%2x%2x", &low, &high) == 2 ? low | (high << 8) : 0u;
    }

    bool sonyPad(const char *guid)
    {
        return guid != nullptr && std::strlen(guid) == 32 && guidWord(guid, 8) == 0x054cu;
    }
}
#endif

#if defined(__linux__)
namespace
{
    int g_fd = -1;
    float g_scale[6] = {}; // per unit: g for the accelerometer, deg/s for the gyro
    float g_axis[6] = {};  // ABS_X..ABS_RZ
    uint32_t g_stamp = 0, g_lastStamp = 0;
    bool g_stamped = false;

    bool nodeOpen() { return g_fd >= 0; }

    void closeNode()
    {
        if (g_fd >= 0)
            ::close(g_fd);
        g_fd = -1;
        g_stamped = false;
        g_filter = Ps2GyroFilter{};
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

    // Everything that has arrived; false when the pad is gone.
    bool readNode()
    {
        struct input_event events[64];
        for (;;)
        {
            const ssize_t got = ::read(g_fd, events, sizeof(events));
            if (got < 0 && errno == ENODEV)
                return false;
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
        return true;
    }
}
#elif defined(_WIN32)
namespace
{
    HANDLE g_file = INVALID_HANDLE_VALUE;
    OVERLAPPED g_wait{};
    bool g_pending = false; // a read is under way into g_report
    uint8_t g_report[Ps2MotionReport::kReportSize];
    Ps2MotionReport g_motion;

    bool nodeOpen() { return g_file != INVALID_HANDLE_VALUE; }

    void closeNode()
    {
        if (g_pending)
        {
            DWORD got = 0;
            CancelIo(g_file);
            GetOverlappedResult(g_file, &g_wait, &got, TRUE); // g_report is ours again
            g_pending = false;
        }
        if (g_file != INVALID_HANDLE_VALUE)
            CloseHandle(g_file);
        if (g_wait.hEvent != nullptr)
            CloseHandle(g_wait.hEvent);
        g_file = INVALID_HANDLE_VALUE;
        g_wait = OVERLAPPED{};
        g_filter = Ps2GyroFilter{};
    }

    bool usePad(HANDLE file, unsigned product)
    {
        // The pad itself among the device's parts, connected by cable.
        PHIDP_PREPARSED_DATA parsed = nullptr;
        HIDP_CAPS caps{};
        bool ok = HidD_GetPreparsedData(file, &parsed) != FALSE;
        if (ok)
        {
            ok = HidP_GetCaps(parsed, &caps) == HIDP_STATUS_SUCCESS && caps.UsagePage == 1 && caps.Usage == 5 &&
                 caps.InputReportByteLength == Ps2MotionReport::kReportSize;
            HidD_FreePreparsedData(parsed);
        }
        if (!ok || !g_motion.setPad(0x054cu, product))
            return false;
        std::vector<uint8_t> feature(std::max<size_t>(caps.FeatureReportByteLength, 64));
        feature[0] = g_motion.calibrationReport();
        const bool calibrated = HidD_GetFeature(file, feature.data(), static_cast<ULONG>(feature.size())) &&
                                g_motion.calibrate(feature.data(), feature.size());
        if (!calibrated)
            std::fprintf(stderr, "[gyro] no calibration from the controller, using the usual values\n");
        HidD_SetNumInputBuffers(file, 64); // a slow frame's worth, and more
        g_wait = OVERLAPPED{};
        g_wait.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        return g_wait.hEvent != nullptr;
    }

    bool openNode(const std::string &guid)
    {
        const unsigned product = guidWord(guid.c_str(), 16);
        // Only the wanted pad is opened, by its name; Bluetooth names differ.
        char wanted[32];
        std::snprintf(wanted, sizeof wanted, "vid_054c&pid_%04x", product);
        GUID hid;
        HidD_GetHidGuid(&hid);
        const HDEVINFO list = SetupDiGetClassDevsA(&hid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (list == INVALID_HANDLE_VALUE)
            return false;
        SP_DEVICE_INTERFACE_DATA entry{};
        entry.cbSize = sizeof entry;
        for (DWORD i = 0; !nodeOpen() && SetupDiEnumDeviceInterfaces(list, nullptr, &hid, i, &entry); ++i)
        {
            DWORD size = 0;
            SetupDiGetDeviceInterfaceDetailA(list, &entry, nullptr, 0, &size, nullptr);
            if (size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A))
                continue;
            std::vector<DWORD> space(size / sizeof(DWORD) + 1);
            auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_A *>(space.data());
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
            if (!SetupDiGetDeviceInterfaceDetailA(list, &entry, detail, size, nullptr, nullptr))
                continue;
            std::string path = detail->DevicePath;
            std::transform(path.begin(), path.end(), path.begin(),
                           [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); });
            if (path.find(wanted) == std::string::npos)
                continue;
            const HANDLE file = CreateFileA(detail->DevicePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                            OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
            if (file == INVALID_HANDLE_VALUE)
                continue;
            if (usePad(file, product))
                g_file = file;
            else
                CloseHandle(file);
        }
        SetupDiDestroyDeviceInfoList(list);
        return nodeOpen();
    }

    // Everything that has arrived; false when the pad is gone.
    bool readNode()
    {
        for (int reports = 0; reports < 256; ++reports)
        {
            DWORD got = 0;
            if (!g_pending)
            {
                ResetEvent(g_wait.hEvent);
                if (!ReadFile(g_file, g_report, sizeof g_report, nullptr, &g_wait) && GetLastError() != ERROR_IO_PENDING)
                    return false;
                g_pending = true;
            }
            if (!GetOverlappedResult(g_file, &g_wait, &got, FALSE))
            {
                if (GetLastError() == ERROR_IO_INCOMPLETE)
                    return true; // finished by a later call
                g_pending = false;
                return false;
            }
            g_pending = false;
            float gyro[3], accel[3], seconds = 0.0f;
            if (g_motion.read(g_report, got, gyro, accel, seconds))
                g_filter.sample(gyro, accel, seconds);
        }
        return true;
    }
}
#endif

#if defined(__linux__) || defined(_WIN32)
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
    if (!nodeOpen())
    {
        // Looking for the device takes a moment: not every frame, not forever.
        const auto now = std::chrono::steady_clock::now();
        if (g_tries >= 5 || now < g_nextTry)
            return false;
        ++g_tries;
        g_nextTry = now + std::chrono::seconds(2);
        const bool found = openNode(g_guid);
        std::fprintf(stderr, "[gyro] motion sensors of the controller %s\n", found ? "found" : "not found");
        return found;
    }
    if (!readNode())
    {
        closeNode(); // unplugged; looked for again
        g_tries = 0;
        return false;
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
