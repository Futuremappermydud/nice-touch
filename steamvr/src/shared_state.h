// Controller state that service/nice_touch_service.py publishes in /dev/shm.
// Keep in sync with STATE_FORMAT in service/nice_touch_service.py.
#pragma once

#include <cstddef>
#include <cstdint>

namespace nice_touch {

constexpr uint32_t kStateMagic = 0x3153544e;  // "NTS1"

enum StateFlags : uint32_t {
    kConnected = 1u << 0,          // the controller's uplink arrived recently
    kOrientationValid = 1u << 1,   // the IMU filter has converged
};

enum Buttons : uint32_t {
    kButtonA = 1u << 0,  // A on the right controller, X on the left
    kButtonB = 1u << 1,  // B or Y
    kButtonStick = 1u << 2,
    kButtonSystem = 1u << 3,
};

enum Touches : uint32_t {
    kTouchA = 1u << 0,
    kTouchB = 1u << 1,
    kTouchStick = 1u << 2,
    kTouchThumbrest = 1u << 3,
    kTouchTrigger = 1u << 4,
    kTouchGrip = 1u << 5,
};

// Little-endian. The service rewrites the whole block at once. checksum is the
// CRC-32 (zlib) of the block with checksum set to zero; readers drop blocks that fail it.
struct SharedState {
    uint32_t magic;
    uint32_t seq;            // increments on every publish
    uint32_t flags;
    uint32_t buttons;
    uint32_t touches;
    uint32_t battery;        // percent, or 255 when unknown
    uint32_t hand;           // 0 left, 1 right
    uint32_t checksum;
    double sample_time;      // CLOCK_MONOTONIC seconds of the newest IMU sample
    double heartbeat;        // CLOCK_MONOTONIC seconds of the service's last publish
    float orientation[4];    // w, x, y, z: controller frame to gravity-aligned world (+Y up)
    float angular_velocity[3];  // rad/s in the world frame
    float trigger;
    float grip;
    float stick_x;
    float stick_y;
    uint64_t serial;         // controller UUID
    float accel[3];          // newest IMU sample, controller frame, m/s^2 (raw, includes gravity)
    float gyro[3];           // newest IMU sample, controller frame, rad/s (raw, not bias-corrected)
    uint32_t imu_timestamp;  // controller microseconds of that sample; changes with each new sample
    uint32_t reserved;
};

static_assert(offsetof(SharedState, sample_time) == 32);
static_assert(offsetof(SharedState, orientation) == 48);
static_assert(offsetof(SharedState, trigger) == 76);
static_assert(offsetof(SharedState, serial) == 96);
static_assert(offsetof(SharedState, accel) == 104);
static_assert(sizeof(SharedState) == 136);

}  // namespace nice_touch
