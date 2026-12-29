// Opt-in split motion devices for the OPD2515 lockwake-fix-2 branch.
// sns-hid2=0 or absent keeps the existing driver. 1 splits the sensors.
// 2 also prepends a constant-only keyboard collection for matching experiments.
// Interface matching and timestamp acceptance still require on-device checks.
#ifndef OPD2515_MOTION_HID_H
#define OPD2515_MOTION_HID_H

#include <stddef.h>
#include <stdint.h>

namespace opd2515_motion {

enum Kind : uint8_t { kNone = 0, kAccel = 1, kGyro = 2, kOrient = 3, kKinds = 4 };

// The catalogue personality matches the interface by these; the interface has them only through newVendorIDNumber/newProductIDNumber.
static constexpr uint32_t kVendorId = 0x22d9u;
static constexpr uint32_t kProductId[kKinds] = {0u, 0x2517u, 0x2518u, 0x2519u};
static constexpr const char *kName[kKinds] = {"none", "accel", "gyro", "orient"};
// Property the event driver publishes once it has accepted the elements.
static constexpr const char *kParsedKey[kKinds] = {"", "Accel", "Gyro", "DeviceOrientation"};

static constexpr uint8_t  kReportId[kKinds] = {0u, 4u, 6u, 5u};
static constexpr uint32_t kVectorReportBytes = 7u;    // id, int16 x 3
static constexpr uint32_t kOrientReportBytes = 10u;   // id, flags, uint64 time
static constexpr uint32_t kReplayMs = 5000u;          // a client may attach after the first event by itself
static constexpr uint32_t kReplayCount = 36u;         // three minutes after the driver attached, then changes only

// int16 x 3 in milli-g / milli-rad/s, Unit Exponent -3.
static constexpr unsigned char kAccelDescriptor[] = {
    0x06,0x00,0xff, 0x09,0x03, 0xa1,0x01, 0x85,0x04,
    0x05,0x20, 0x0a,0x53,0x04, 0x0a,0x54,0x04, 0x0a,0x55,0x04,
    0x16,0x00,0x80, 0x26,0xff,0x7f, 0x55,0x0d, 0x75,0x10, 0x95,0x03, 0x81,0x02, 0xc0
};
static constexpr unsigned char kGyroDescriptor[] = {
    0x06,0x00,0xff, 0x09,0x09, 0xa1,0x01, 0x85,0x06,
    0x05,0x20, 0x0a,0x57,0x04, 0x0a,0x58,0x04, 0x0a,0x59,0x04,
    0x16,0x00,0x80, 0x26,0xff,0x7f, 0x55,0x0d, 0x75,0x10, 0x95,0x03, 0x81,0x02, 0xc0
};
// 0xff0c/0x64..0x6a one bit each, one bit of padding, then Physical {0xff00,0x23} with 0xff15/2, 8 x 8 bits.
static constexpr unsigned char kOrientDescriptor[] = {
    0x05,0x20, 0x09,0x8a, 0xa1,0x01, 0x85,0x05,
    0x06,0x0c,0xff, 0x19,0x64, 0x29,0x6a, 0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x07, 0x81,0x02,
    0x75,0x01, 0x95,0x01, 0x81,0x03,
    0x06,0x00,0xff, 0x09,0x23, 0xa1,0x00,
    0x06,0x15,0xff, 0x09,0x02, 0x15,0x00, 0x26,0xff,0x00, 0x75,0x08, 0x95,0x08, 0x81,0x02,
    0xc0, 0xc0
};

static inline const unsigned char *descriptor(uint8_t kind, size_t *size) {
    switch (kind) {
    case kAccel:  *size = sizeof(kAccelDescriptor);  return kAccelDescriptor;
    case kGyro:   *size = sizeof(kGyroDescriptor);   return kGyroDescriptor;
    case kOrient: *size = sizeof(kOrientDescriptor); return kOrientDescriptor;
    default:      *size = 0u;                        return nullptr;
    }
}

static inline int16_t clamp16(int64_t v) {
    return v > 32767 ? (int16_t)32767 : v < -32768 ? (int16_t)-32768 : (int16_t)v;
}
// The ADSP reports the reaction to gravity in Android's axes (+X right, +Y top, +Z out of the screen: +9807 mm/s^2 on the axis that
// points up). Apple's accelerometer has the same axes and the opposite sign on all three (portrait -1 g on Y, face up -1 g on Z);
// v2 turned Y only, a mirrored frame. The gyro has the same sign in both.
static inline int16_t accelMilliG(int32_t mmS2) { return clamp16(-(int64_t)mmS2 * 1000 / 9806); }
static inline int16_t gyroMilliRad(int32_t mradS) { return clamp16(mradS); }

// Orient codes of Opd2515OrientProto.h: 0 portrait, 1 left edge up, 2 upside down, 3 right edge up. The usage is 0x64 plus the
// UIDeviceOrientation: portrait 1, upside down 2, landscape left 3 (right edge up), landscape right 4 (left edge up).
static inline uint8_t orientUsage(int32_t orient) {
    return orient == 0 ? 0x65u : orient == 1 ? 0x68u : orient == 2 ? 0x66u : orient == 3 ? 0x67u : 0u;
}
static inline uint8_t orientFlags(int32_t orient) {
    const uint8_t usage = orientUsage(orient);
    return usage ? (uint8_t)(1u << (usage - 0x64u)) : (uint8_t)0u;
}

static inline void packVector(uint8_t kind, int16_t x, int16_t y, int16_t z, unsigned char out[kVectorReportBytes]) {
    const uint16_t v[3] = {(uint16_t)x, (uint16_t)y, (uint16_t)z};
    out[0] = kReportId[kind];
    for (unsigned i = 0; i < 3u; ++i) {
        out[1u + 2u * i] = (unsigned char)(v[i] & 0xffu);
        out[2u + 2u * i] = (unsigned char)(v[i] >> 8);
    }
}
// orient -1 clears every flag, which makes the next report with the same orientation a rising edge again.
static inline void packOrient(int32_t orient, uint64_t stamp, unsigned char out[kOrientReportBytes]) {
    out[0] = kReportId[kOrient];
    out[1] = orientFlags(orient);
    for (unsigned i = 0; i < 8u; ++i) out[2u + i] = (unsigned char)(stamp >> (8u * i));
}

} // namespace opd2515_motion

#endif // OPD2515_MOTION_HID_H
