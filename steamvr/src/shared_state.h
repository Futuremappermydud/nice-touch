// Controller state that the Nice Touch service publishes in /dev/shm.
#pragma once

#include <cstddef>
#include <cstdint>

namespace nice_touch {

constexpr uint32_t kStateMagic = 0x3153544e;  // "NTS1"

enum StateFlags : uint32_t {
    kConnected = 1u << 0,          // the controller's uplink arrived recently
    kOrientationValid = 1u << 1,   // the IMU filter has converged
    // Roy runs Valve's stock firmware, so Frame controllers may connect: driver_cv must be the
    // one to create the shared XRService controller queues (docs/stock-roy-coexistence-handoff.md).
    kRoyShared = 1u << 2,
};

enum Buttons : uint32_t {
    kButtonA = 1u << 0,  // A on the right controller, X on the left
    kButtonB = 1u << 1,  // B or Y
    kButtonStick = 1u << 2,
    kButtonSystem = 1u << 3,
};

// Used by both the touch and proximity masks.
enum Touches : uint32_t {
    kTouchA = 1u << 0,
    kTouchB = 1u << 1,
    kTouchStick = 1u << 2,
    kTouchThumbrest = 1u << 3,
    kTouchTrigger = 1u << 4,
    kTouchGrip = 1u << 5,
};

// Datagram sent by the SteamVR driver to the service's haptics socket.
struct HapticEvent {
    uint64_t serial;
    double issued;
    float duration;
    float amplitude;
};
static_assert(sizeof(HapticEvent) == 24);

// One IMU sample as the controller sent it.
struct ImuRecord {
    double time;        // CLOCK_MONOTONIC seconds
    float accel[3];     // controller frame, m/s^2 (raw, includes gravity)
    float gyro[3];      // controller frame, rad/s (raw, not bias-corrected)
    uint32_t timestamp; // controller microseconds
    uint32_t reserved;
};
static_assert(sizeof(ImuRecord) == 40);

constexpr uint32_t kImuRing = 32;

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
    uint32_t proximity;     // zero in blocks from publishers that predate proximity support
    // Every IMU sample: imu_written counts samples ever written; sample n is imu[n % kImuRing].
    uint32_t imu_written;
    uint32_t reserved;
    ImuRecord imu[kImuRing];
};

static_assert(offsetof(SharedState, sample_time) == 32);
static_assert(offsetof(SharedState, orientation) == 48);
static_assert(offsetof(SharedState, trigger) == 76);
static_assert(offsetof(SharedState, serial) == 96);
static_assert(offsetof(SharedState, accel) == 104);
static_assert(offsetof(SharedState, proximity) == 132);
static_assert(offsetof(SharedState, imu) == 144);
static_assert(sizeof(SharedState) == 144 + 40 * kImuRing);

constexpr double kStaleSeconds = 0.5;

// The controller is on the radio and the service is publishing it. This doesn't depend on
// IMU samples: a controller that sends none still has working buttons (issue #4).
inline bool LinkLive(const SharedState &state, double now) {
    return (state.flags & kConnected) && now - state.heartbeat < kStaleSeconds;
}
// IMU samples are arriving, so the orientation can be used.
inline bool ImuLive(const SharedState &state, double now) {
    return LinkLive(state, now) && now - state.sample_time < kStaleSeconds;
}
// When the inputs were read: with the newest IMU sample, or at the last publish without one.
inline double InputTime(const SharedState &state, double now) {
    return ImuLive(state, now) ? state.sample_time : state.heartbeat;
}

}  // namespace nice_touch
