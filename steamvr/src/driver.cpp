// SteamVR driver for a Quest 3 Touch Plus controller hosted by the Frame's Roy radio.
//
// service/nice_touch_service.py runs the radio and publishes input and IMU orientation
// in shared memory (shared_state.h). This driver exposes that as an
// oculus_touch controller. Touch Plus has no position source here, so the
// position comes from an elbow model anchored to the headset, and yaw is
// aligned to the headset at connection and whenever the system button is held.

#include <openvr_driver.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <mutex>
#include <string>
#include <thread>

#include "exposure_tap.h"
#include "qtap.h"
#include "shared_state.h"
#include "xr_feed.h"

using namespace vr;

namespace nice_touch {
namespace {

constexpr const char *kSection = "driver_nice_touch";
constexpr double kStaleSeconds = 0.5;      // treat the controller as gone after this
constexpr double kServiceDeadSeconds = 3.0;
// Experimental: feed the controller to XRService's tracker while this file exists at driver load.
constexpr const char *kXrFeedFlag = "/tmp/nice-touch-xrfeed";
// Hardware ID sent with the config. Copied from the Frame's left controller; what XRService
// does with it is unknown.
constexpr uint64_t kXrHwid = 0x1008010000030001ull;

void Log(const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (VRDriverLog()) VRDriverLog()->Log(text);
}

double Monotonic() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec * 1e-9;
}

uint32_t Crc32(const uint8_t *data, size_t size) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

struct Quat {
    double w = 1, x = 0, y = 0, z = 0;
};

struct Vec3 {
    double x = 0, y = 0, z = 0;
};

Quat Multiply(const Quat &a, const Quat &b) {
    return {a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
            a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w};
}

Vec3 Rotate(const Quat &q, const Vec3 &v) {
    Quat p{0, v.x, v.y, v.z};
    Quat c{q.w, -q.x, -q.y, -q.z};
    Quat r = Multiply(Multiply(q, p), c);
    return {r.x, r.y, r.z};
}

Quat YawRotation(double angle) { return {std::cos(angle / 2), 0, std::sin(angle / 2), 0}; }

// Heading of a direction, as the rotation about +Y that takes -Z onto it.
double Heading(const Vec3 &forward) { return std::atan2(-forward.x, -forward.z); }

// Text of a file under this driver's resources directory, or "" if it cannot be read.
std::string ReadResource(const char *relative) {
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void *>(&ReadResource), &info) || !info.dli_fname) return "";
    std::string path = info.dli_fname;  // .../nice_touch/bin/linuxarm64/driver_nice_touch.so
    for (int i = 0; i < 3; ++i) path = path.substr(0, path.rfind('/'));
    std::ifstream file(path + "/resources/" + relative);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

// Reads the service's shared block, reopening it when the service restarts.
class StateReader {
public:
    explicit StateReader(std::string path) : path_(std::move(path)) {}
    ~StateReader() { Close(); }

    bool Read(SharedState *out) {
        if (!map_ && !Open()) return false;
        alignas(8) uint8_t copy[sizeof(SharedState)];
        for (int attempt = 0; attempt < 4; ++attempt) {
            std::memcpy(copy, map_, sizeof(copy));
            SharedState state;
            std::memcpy(&state, copy, sizeof(state));
            uint32_t checksum = state.checksum;
            std::memset(copy + offsetof(SharedState, checksum), 0, sizeof(uint32_t));
            if (state.magic == kStateMagic && Crc32(copy, sizeof(copy)) == checksum) {
                *out = state;
                if (Monotonic() - state.heartbeat > kServiceDeadSeconds) Close();
                return true;
            }
        }
        Close();
        return false;
    }

private:
    bool Open() {
        double now = Monotonic();
        if (now < next_open_) return false;
        next_open_ = now + 1.0;
        int fd = open(path_.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        struct stat info {};
        if (fstat(fd, &info) != 0 || info.st_size < static_cast<off_t>(sizeof(SharedState))) {
            close(fd);
            return false;
        }
        void *map = mmap(nullptr, sizeof(SharedState), PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if (map == MAP_FAILED) return false;
        map_ = static_cast<const uint8_t *>(map);
        return true;
    }

    void Close() {
        if (map_) munmap(const_cast<uint8_t *>(map_), sizeof(SharedState));
        map_ = nullptr;
    }

    std::string path_;
    const uint8_t *map_ = nullptr;
    double next_open_ = 0;
};

struct ArmModel {
    double elbow_right = 0.19;
    double elbow_down = 0.48;
    double elbow_forward = -0.02;
    double forearm = 0.32;
};

class TouchPlusController : public ITrackedDeviceServerDriver {
public:
    TouchPlusController(bool right, uint64_t serial, ArmModel arm, double recenter_hold, std::string xr_config)
        : right_(right), arm_(arm), recenter_hold_(recenter_hold), xr_config_(std::move(xr_config)) {
        char text[64];
        snprintf(text, sizeof(text), "TouchPlus-%016llx", static_cast<unsigned long long>(serial));
        serial_ = text;
    }

    const char *Serial() const { return serial_.c_str(); }

    EVRInitError Activate(uint32_t object_id) override {
        object_id_ = object_id;
        PropertyContainerHandle_t props = VRProperties()->TrackedDeviceToPropertyContainer(object_id);
        const char *side = right_ ? "right" : "left";
        VRProperties()->SetStringProperty(props, Prop_TrackingSystemName_String, "nice_touch");
        VRProperties()->SetStringProperty(props, Prop_ManufacturerName_String, "Oculus");
        VRProperties()->SetStringProperty(props, Prop_ModelNumber_String,
                                          right_ ? "Touch Plus (Right Controller)" : "Touch Plus (Left Controller)");
        VRProperties()->SetStringProperty(props, Prop_SerialNumber_String, serial_.c_str());
        VRProperties()->SetStringProperty(props, Prop_RenderModelName_String,
                                          right_ ? "oculus_quest_plus_controller_right" : "oculus_quest_plus_controller_left");
        VRProperties()->SetStringProperty(props, Prop_ControllerType_String, "oculus_touch");
        VRProperties()->SetStringProperty(props, Prop_InputProfilePath_String, "{nice_touch}/input/touch_plus_profile.json");
        VRProperties()->SetStringProperty(props, Prop_RegisteredDeviceType_String,
                                          (std::string("nice_touch/touch_plus_") + side).c_str());
        VRProperties()->SetInt32Property(props, Prop_ControllerRoleHint_Int32,
                                         right_ ? TrackedControllerRole_RightHand : TrackedControllerRole_LeftHand);
        VRProperties()->SetInt32Property(props, Prop_DeviceClass_Int32, TrackedDeviceClass_Controller);
        VRProperties()->SetBoolProperty(props, Prop_DeviceIsWireless_Bool, true);
        VRProperties()->SetBoolProperty(props, Prop_DeviceProvidesBatteryStatus_Bool, true);
        VRProperties()->SetBoolProperty(props, Prop_DeviceCanPowerOff_Bool, false);
        VRProperties()->SetBoolProperty(props, Prop_Identifiable_Bool, false);

        IVRDriverInput *input = VRDriverInput();
        input->CreateBooleanComponent(props, "/input/a/click", &a_click_);
        input->CreateBooleanComponent(props, "/input/a/touch", &a_touch_);
        input->CreateBooleanComponent(props, "/input/b/click", &b_click_);
        input->CreateBooleanComponent(props, "/input/b/touch", &b_touch_);
        input->CreateBooleanComponent(props, "/input/system/click", &system_click_);
        input->CreateBooleanComponent(props, "/input/system/touch", &system_touch_);
        input->CreateBooleanComponent(props, "/input/joystick/click", &stick_click_);
        input->CreateBooleanComponent(props, "/input/joystick/touch", &stick_touch_);
        input->CreateScalarComponent(props, "/input/joystick/x", &stick_x_, VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided);
        input->CreateScalarComponent(props, "/input/joystick/y", &stick_y_, VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided);
        input->CreateScalarComponent(props, "/input/trigger/value", &trigger_value_, VRScalarType_Absolute, VRScalarUnits_NormalizedOneSided);
        input->CreateBooleanComponent(props, "/input/trigger/click", &trigger_click_);
        input->CreateBooleanComponent(props, "/input/trigger/touch", &trigger_touch_);
        input->CreateScalarComponent(props, "/input/grip/value", &grip_value_, VRScalarType_Absolute, VRScalarUnits_NormalizedOneSided);
        input->CreateBooleanComponent(props, "/input/grip/touch", &grip_touch_);
        input->CreateBooleanComponent(props, "/input/thumbrest/touch", &thumbrest_touch_);
        input->CreateHapticComponent(props, "/output/haptic", &haptic_);
        Log("nice_touch: activated %s as device %u\n", serial_.c_str(), object_id);
        return VRInitError_None;
    }

    void Deactivate() override {
        feed_.Abandon();
        object_id_ = k_unTrackedDeviceIndexInvalid;
    }
    void EnterStandby() override {}
    void *GetComponent(const char *) override { return nullptr; }
    void DebugRequest(const char *, char *response, uint32_t size) override {
        if (size) response[0] = 0;
    }
    DriverPose_t GetPose() override {
        std::lock_guard<std::mutex> lock(pose_mutex_);
        return pose_;
    }

    void Recenter() { recenter_requested_ = true; }

    void Update(const SharedState *state, double now) {
        if (object_id_ == k_unTrackedDeviceIndexInvalid) return;
        bool connected = state && (state->flags & kConnected) && now - state->sample_time < kStaleSeconds;
        bool oriented = connected && (state->flags & kOrientationValid);

        DriverPose_t pose{};
        pose.qWorldFromDriverRotation.w = 1;
        pose.qDriverFromHeadRotation.w = 1;
        pose.deviceIsConnected = connected;
        pose.poseIsValid = oriented;
        pose.result = oriented ? TrackingResult_Running_OK : TrackingResult_Running_OutOfRange;
        pose.willDriftInYaw = true;
        pose.shouldApplyHeadModel = false;

        if (oriented) {
            Quat sensor{state->orientation[0], state->orientation[1], state->orientation[2], state->orientation[3]};
            TrackedDevicePose_t hmd{};
            VRServerDriverHost()->GetRawTrackedDevicePoses(0, &hmd, 1);
            Vec3 head{};
            double head_heading = 0;
            if (hmd.bPoseIsValid) {
                const HmdMatrix34_t &m = hmd.mDeviceToAbsoluteTracking;
                head = {m.m[0][3], m.m[1][3], m.m[2][3]};
                head_heading = Heading({-m.m[0][2], -m.m[1][2], -m.m[2][2]});
            }
            if (!was_oriented_ || recenter_requested_) {
                // Turn the controller's heading onto the headset's.
                Vec3 forward = Rotate(sensor, {0, 0, -1});
                double controller_heading = Heading(forward);
                if (std::hypot(forward.x, forward.z) < 0.3) {
                    // Pointing near vertical: use the controller's up axis for heading instead.
                    Vec3 up = Rotate(sensor, {0, 1, 0});
                    controller_heading = Heading({up.x, 0, up.z});
                }
                yaw_offset_ = YawRotation(head_heading - controller_heading);
                recenter_requested_ = false;
                Log("nice_touch: aligned %s heading to the headset\n", serial_.c_str());
            }
            Quat rotation = Multiply(yaw_offset_, sensor);
            Quat body = YawRotation(head_heading);
            double side = right_ ? 1.0 : -1.0;
            Vec3 elbow = Rotate(body, {side * arm_.elbow_right, -arm_.elbow_down, -arm_.elbow_forward});
            Vec3 forearm = Rotate(rotation, {0, 0, -arm_.forearm});
            pose.vecPosition[0] = head.x + elbow.x + forearm.x;
            pose.vecPosition[1] = head.y + elbow.y + forearm.y;
            pose.vecPosition[2] = head.z + elbow.z + forearm.z;
            pose.qRotation = {rotation.w, rotation.x, rotation.y, rotation.z};
            Vec3 omega = Rotate(yaw_offset_, {state->angular_velocity[0], state->angular_velocity[1], state->angular_velocity[2]});
            pose.vecAngularVelocity[0] = omega.x;
            pose.vecAngularVelocity[1] = omega.y;
            pose.vecAngularVelocity[2] = omega.z;
            // The sample is older than now; SteamVR extrapolates it forward with the angular velocity.
            pose.poseTimeOffset = state->sample_time - now;
        }
        was_oriented_ = oriented;
        {
            std::lock_guard<std::mutex> lock(pose_mutex_);
            pose_ = pose;
        }
        VRServerDriverHost()->TrackedDevicePoseUpdated(object_id_, pose, sizeof(pose));

        if (connected) UpdateInput(*state, now);
        if (connected) FeedXr(*state, now);
        PropertyContainerHandle_t props = VRProperties()->TrackedDeviceToPropertyContainer(object_id_);
        if (connected && state->battery <= 100 && state->battery != battery_) {
            battery_ = state->battery;
            VRProperties()->SetFloatProperty(props, Prop_DeviceBatteryPercentage_Float, battery_ / 100.0f);
        }
    }

private:
    // Runs on the driver's update thread: the block-queue calls must stay off vrserver's main thread.
    void FeedXr(const SharedState &state, double now) {
        if (!feed_.Running()) {
            if (xr_config_.empty() || feed_tried_) return;
            feed_tried_ = true;
            XrLog("nice_touch: starting xrservice feed for device %u\n", object_id_);
            feed_.Start(object_id_, kXrHwid, xr_config_);
            return;
        }
        if (access("/tmp/nice-touch-xrconfig", F_OK) == 0) {
            // Diagnostic: resend the connect event with this config.
            std::ifstream file("/tmp/nice-touch-xrconfig");
            std::stringstream text;
            text << file.rdbuf();
            unlink("/tmp/nice-touch-xrconfig");
            feed_.Resend(text.str());
        }
        if (state.imu_timestamp != last_imu_timestamp_) {
            last_imu_timestamp_ = state.imu_timestamp;
            feed_.PushImu(state.sample_time + MonotonicToRaw(), state.accel, state.gyro);
        }
        if (now >= next_pose_log_) {
            next_pose_log_ = now + 2.0;
            XrPose p{};
            if (feed_.ReadPose(&p)) {
                Log("nice_touch: xrservice pose t=%.4f (age %.3f) q=%.3f %.3f %.3f %.3f p=%.3f %.3f %.3f\n", p.time,
                    now + MonotonicToRaw() - p.time, p.q[0], p.q[1], p.q[2], p.q[3], p.position[0], p.position[1],
                    p.position[2]);
            } else {
                Log("nice_touch: no xrservice pose yet\n");
            }
        }
    }

    void UpdateInput(const SharedState &state, double now) {
        IVRDriverInput *input = VRDriverInput();
        double age = now - state.sample_time;
        bool system = state.buttons & kButtonSystem;
        input->UpdateBooleanComponent(a_click_, state.buttons & kButtonA, age);
        input->UpdateBooleanComponent(a_touch_, (state.touches & kTouchA) || (state.buttons & kButtonA), age);
        input->UpdateBooleanComponent(b_click_, state.buttons & kButtonB, age);
        input->UpdateBooleanComponent(b_touch_, (state.touches & kTouchB) || (state.buttons & kButtonB), age);
        input->UpdateBooleanComponent(system_click_, system, age);
        input->UpdateBooleanComponent(system_touch_, system, age);
        input->UpdateBooleanComponent(stick_click_, state.buttons & kButtonStick, age);
        input->UpdateBooleanComponent(stick_touch_, (state.touches & kTouchStick) || (state.buttons & kButtonStick), age);
        input->UpdateScalarComponent(stick_x_, state.stick_x, age);
        input->UpdateScalarComponent(stick_y_, state.stick_y, age);
        input->UpdateScalarComponent(trigger_value_, state.trigger, age);
        trigger_down_ = trigger_down_ ? state.trigger > 0.7f : state.trigger > 0.85f;
        input->UpdateBooleanComponent(trigger_click_, trigger_down_, age);
        input->UpdateBooleanComponent(trigger_touch_, (state.touches & kTouchTrigger) || state.trigger > 0.05f, age);
        input->UpdateScalarComponent(grip_value_, state.grip, age);
        input->UpdateBooleanComponent(grip_touch_, (state.touches & kTouchGrip) || state.grip > 0.05f, age);
        input->UpdateBooleanComponent(thumbrest_touch_, state.touches & kTouchThumbrest, age);

        if (system && !system_down_) system_since_ = now;
        if (system && !recentered_this_hold_ && now - system_since_ >= recenter_hold_) {
            recenter_requested_ = true;
            recentered_this_hold_ = true;
        }
        if (!system) recentered_this_hold_ = false;
        system_down_ = system;
    }

    bool right_;
    ArmModel arm_;
    double recenter_hold_;
    std::string serial_;
    std::string xr_config_;
    XrFeed feed_;
    bool feed_tried_ = false;
    uint32_t last_imu_timestamp_ = 0;
    double next_pose_log_ = 0;
    uint32_t object_id_ = k_unTrackedDeviceIndexInvalid;
    std::mutex pose_mutex_;
    DriverPose_t pose_{};
    Quat yaw_offset_;
    bool was_oriented_ = false;
    std::atomic<bool> recenter_requested_{false};
    bool trigger_down_ = false;
    bool system_down_ = false;
    bool recentered_this_hold_ = false;
    double system_since_ = 0;
    uint32_t battery_ = 255;
    VRInputComponentHandle_t a_click_{}, a_touch_{}, b_click_{}, b_touch_{}, system_click_{}, system_touch_{};
    VRInputComponentHandle_t stick_click_{}, stick_touch_{}, stick_x_{}, stick_y_{};
    VRInputComponentHandle_t trigger_value_{}, trigger_click_{}, trigger_touch_{};
    VRInputComponentHandle_t grip_value_{}, grip_touch_{}, thumbrest_touch_{}, haptic_{};
};

class Provider : public IServerTrackedDeviceProvider {
public:
    EVRInitError Init(IVRDriverContext *context) override {
        VR_INIT_SERVER_DRIVER_CONTEXT(context);
        QtapInstall(context);
        XrFetchInterfaces();
        char path[256] = "/dev/shm/nice-touch-right";
        EVRSettingsError error = VRSettingsError_None;
        VRSettings()->GetString(kSection, "stateFile", path, sizeof(path), &error);
        arm_.elbow_right = Setting("elbowRight", arm_.elbow_right);
        arm_.elbow_down = Setting("elbowDown", arm_.elbow_down);
        arm_.elbow_forward = Setting("elbowForward", arm_.elbow_forward);
        arm_.forearm = Setting("forearmLength", arm_.forearm);
        recenter_hold_ = Setting("recenterHoldSeconds", 1.0);
        reader_ = new StateReader(path);
        struct stat flag {};
        if (stat(kXrFeedFlag, &flag) == 0) {
            xr_config_ = ReadResource("config/touch_plus_right.json");
            Log("nice_touch: xrservice feed enabled, config %zu bytes\n", xr_config_.size());
        }
        running_ = true;
        thread_ = std::thread(&Provider::Loop, this);
        Log("nice_touch: reading controller state from %s\n", path);
        return VRInitError_None;
    }

    void Cleanup() override {
        running_ = false;
        if (thread_.joinable()) thread_.join();
        delete reader_;
        reader_ = nullptr;
        ExposureTapRemove();
        QtapRemove();
        VR_CLEANUP_SERVER_DRIVER_CONTEXT();
    }

    const char *const *GetInterfaceVersions() override { return k_InterfaceVersions; }

    void RunFrame() override {
        VREvent_t event{};
        while (VRServerDriverHost()->PollNextEvent(&event, sizeof(event))) {
            // Haptics are not implemented: the downlink to the controller is not decoded yet.
        }
        std::lock_guard<std::mutex> lock(add_mutex_);
        if (pending_ && !added_) {
            added_ = VRServerDriverHost()->TrackedDeviceAdded(pending_->Serial(), TrackedDeviceClass_Controller, pending_);
            if (added_) {
                controller_ = pending_;
            } else {
                Log("nice_touch: SteamVR refused %s\n", pending_->Serial());
            }
            pending_ = nullptr;
        }
    }

    bool ShouldBlockStandbyMode() override { return false; }
    void EnterStandby() override {}
    void LeaveStandby() override {}

private:
    float Setting(const char *key, double fallback) {
        EVRSettingsError error = VRSettingsError_None;
        float value = VRSettings()->GetFloat(kSection, key, &error);
        return error == VRSettingsError_None ? value : static_cast<float>(fallback);
    }

    void Loop() {
        SharedState state{};
        while (running_) {
            if (access("/tmp/nice-touch-xrselftest-now", F_OK) == 0) {
                // Diagnostic: the file holds the queue path to create.
                char path[128] = "/nice_touch/selftest";
                if (FILE *f = std::fopen("/tmp/nice-touch-xrselftest-now", "r")) {
                    if (std::fscanf(f, "%127s", path) != 1) std::strcpy(path, "/nice_touch/selftest");
                    std::fclose(f);
                }
                unlink("/tmp/nice-touch-xrselftest-now");
                XrSelfTest(path);
            }
            bool have = reader_->Read(&state);
            double now = Monotonic();
            if (!xr_config_.empty() && !exposure_tap_ && now >= next_tap_try_) {
                exposure_tap_ = ExposureTapInstall();
                next_tap_try_ = now + 1.0;
            }
            bool connected = have && (state.flags & kConnected) && now - state.sample_time < kStaleSeconds;
            {
                std::lock_guard<std::mutex> lock(add_mutex_);
                if (connected && !added_ && !pending_ && !controller_) {
                    // SteamVR wants TrackedDeviceAdded from its own thread; RunFrame does it.
                    pending_ = new TouchPlusController(state.hand != 0, state.serial, arm_, recenter_hold_, xr_config_);
                }
            }
            if (TouchPlusController *controller = controller_.load()) controller->Update(have ? &state : nullptr, now);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    StateReader *reader_ = nullptr;
    std::string xr_config_;
    bool exposure_tap_ = false;
    double next_tap_try_ = 0;
    ArmModel arm_;
    double recenter_hold_ = 1.0;
    std::atomic<bool> running_{false};
    std::thread thread_;
    std::mutex add_mutex_;
    TouchPlusController *pending_ = nullptr;
    std::atomic<TouchPlusController *> controller_{nullptr};
    bool added_ = false;
};

Provider g_provider;

}  // namespace
}  // namespace nice_touch

extern "C" __attribute__((visibility("default"))) void *HmdDriverFactory(const char *interface_name, int *return_code) {
    if (std::strcmp(interface_name, IServerTrackedDeviceProvider_Version) == 0) return &nice_touch::g_provider;
    if (return_code) *return_code = VRInitError_Init_InterfaceNotFound;
    return nullptr;
}
