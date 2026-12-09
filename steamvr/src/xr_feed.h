// Feeds a controller to XRService's built-in controller tracker through the block
// queues driver_cv uses for the Frame's own controllers
// (docs/xrservice-controller-queues.md), and reads back the pose XRService solves.
#pragma once

#include <cstdint>
#include <string>

namespace nice_touch {

// Pose block XRService writes to /xrservice/controller_<id>/pose.
struct XrPose {
    uint32_t id;
    uint32_t unused;
    double time;          // CLOCK_MONOTONIC_RAW seconds
    double q[4];          // w, x, y, z
    double position[3];
    double velocity[3];
    double angular_velocity[3];
    double acceleration[3];
};
static_assert(sizeof(XrPose) == 144);

class XrFeed {
public:
    ~XrFeed() { Abandon(); }

    // Joins (or creates) the queues and sends the connect event. config_json is the
    // controller config; it is sent as both the "onboard" and the "default" JSON.
    // With join_shared, the shared controller data and event queues are only joined, never
    // created: driver_cv's first Frame controller fails if they already exist, so when Frame
    // controllers can connect Start fails until driver_cv has made them.
    bool Start(uint32_t id, uint64_t hwid, const std::string &config_json, bool join_shared);
    // Sends a disconnect event and destroys the queues this feed created. Not on vrserver's main thread.
    void Stop();
    // Forgets the queues without calling into vrserver (safe from Deactivate and at shutdown).
    void Abandon() { running_ = connected_ = false; iface_ = nullptr; }
    bool Running() const { return running_; }
    bool Connected() const { return connected_; }
    bool SetConnected(bool connected);

    // Replaces the config and sends a new connect event.
    bool Resend(const std::string &config_json);

    // One IMU sample: time in CLOCK_MONOTONIC_RAW seconds, controller frame, m/s^2 and rad/s.
    void PushImu(double time, const float accel[3], const float gyro[3]);

    // Latest pose from XRService, if there is one.
    bool ReadPose(XrPose *out);

private:
    bool OpenQueue(const char *path, uint32_t data, uint32_t count, uint32_t flags, bool may_create, uint64_t *handle,
                   bool *created);
    bool SendEvent(uint32_t type);

    void *iface_ = nullptr;
    bool running_ = false;
    bool connected_ = false;
    uint32_t id_ = 0;
    uint64_t hwid_ = 0;
    std::string config_;
    std::string serial_;
    uint64_t data_ = 0, event_ = 0, pose_ = 0;
    bool data_created_ = false, event_created_ = false, pose_created_ = false;
    uint64_t imu_count_ = 0;
    bool waiting_logged_ = false;
};

// Log to vrserver and to /tmp/nice-touch-xrfeed.log.
void XrLog(const char *format, ...);

// Call from the provider's Init: the block-queue interface is only valid when fetched there.
void XrFetchInterfaces();

// Diagnostic: create, write and destroy a dummy queue.
void XrSelfTest(const char *path);

// Seconds to add to a CLOCK_MONOTONIC time to get CLOCK_MONOTONIC_RAW.
double MonotonicToRaw();

}  // namespace nice_touch
