#ifndef PS2_PAD_MOTION_REPORT_H
#define PS2_PAD_MOTION_REPORT_H

// The motion sensors in the USB input reports of the DualShock 4 and DualSense,
// for systems whose driver does not offer them (Windows). Layouts and the
// calibration's meaning as in Linux's hid-playstation. No system calls here.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

class Ps2MotionReport
{
public:
    // False: not a pad this can read.
    bool setPad(unsigned vendor, unsigned product)
    {
        *this = Ps2MotionReport{};
        if (vendor != 0x054cu)
            return false;
        m_dualSense = product == 0x0ce6u || product == 0x0df2u; // and Edge
        m_known = m_dualSense || product == 0x05c4u || product == 0x09ccu || product == 0x0ba0u;
        for (int i = 0; i < 3; ++i)
        {
            m_gyroScale[i] = 2048.0f / 32768.0f;
            m_accelScale[i] = 4.0f / 32768.0f;
        }
        return m_known;
    }
    uint8_t calibrationReport() const { return m_dualSense ? 0x05 : 0x02; }
    static constexpr size_t kCalibrationSize = 35; // what is read of it
    static constexpr size_t kReportSize = 64;

    // The feature report, its number first. False: useless values, and the
    // sensors' nominal ranges stay in use.
    bool calibrate(const uint8_t *data, size_t size)
    {
        if (!m_known || size < kCalibrationSize || data[0] != calibrationReport())
            return false;
        // The DualShock 4 has the three plus values first over USB.
        static constexpr int kPlus[2][3] = {{7, 9, 11}, {7, 11, 15}}, kMinus[2][3] = {{13, 15, 17}, {9, 13, 17}};
        const float speed = static_cast<float>(word(data + 19) + word(data + 21));
        float gyro[3], accel[3], rest[3];
        for (int i = 0; i < 3; ++i)
        {
            const int bias = word(data + 1 + i * 2);
            const int range = std::abs(word(data + kPlus[m_dualSense][i]) - bias) + std::abs(word(data + kMinus[m_dualSense][i]) - bias);
            const int plus = word(data + 23 + i * 4), twoG = plus - word(data + 25 + i * 4);
            if (range == 0 || twoG == 0)
                return false;
            gyro[i] = speed / static_cast<float>(range);
            accel[i] = 2.0f / static_cast<float>(twoG);
            rest[i] = static_cast<float>(plus) - static_cast<float>(twoG) * 0.5f;
            // Copies of these pads can answer with nonsense.
            if (!(gyro[i] > 0.03f && gyro[i] < 0.13f) || !(accel[i] > 0.00006f && accel[i] < 0.00025f))
                return false;
        }
        for (int i = 0; i < 3; ++i)
            m_gyroScale[i] = gyro[i], m_accelScale[i] = accel[i], m_accelRest[i] = rest[i];
        return true;
    }

    // One input report, its number first: deg/s, g, and the seconds since the
    // last one by the pad's own clock (0 for the first).
    bool read(const uint8_t *data, size_t size, float gyro[3], float accel[3], float &seconds)
    {
        if (!m_known || size < kReportSize || data[0] != 0x01)
            return false;
        const uint8_t *sensors = data + (m_dualSense ? 16 : 13);
        for (int i = 0; i < 3; ++i)
        {
            gyro[i] = static_cast<float>(word(sensors + i * 2)) * m_gyroScale[i];
            accel[i] = (static_cast<float>(word(sensors + 6 + i * 2)) - m_accelRest[i]) * m_accelScale[i];
        }
        if (m_dualSense)
        {
            const uint32_t stamp = data[28] | (data[29] << 8) | (data[30] << 16) | (static_cast<uint32_t>(data[31]) << 24);
            seconds = static_cast<float>(stamp - m_stamp) / 3.0e6f; // thirds of a microsecond
            m_stamp = stamp;
        }
        else
        {
            const uint16_t stamp = static_cast<uint16_t>(data[10] | (data[11] << 8));
            seconds = static_cast<float>(static_cast<uint16_t>(stamp - m_stamp)) * 16.0f / 3.0e6f;
            m_stamp = stamp;
        }
        if (!m_stamped)
            seconds = 0.0f;
        m_stamped = true;
        return true;
    }

private:
    static int word(const uint8_t *p) { return static_cast<int16_t>(p[0] | (p[1] << 8)); }

    bool m_known = false, m_dualSense = false, m_stamped = false;
    uint32_t m_stamp = 0;
    float m_gyroScale[3] = {}, m_accelScale[3] = {}, m_accelRest[3] = {};
};

#endif
