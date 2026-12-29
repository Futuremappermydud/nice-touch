// SteamVR driver for a Quest 3 Touch Plus controller hosted by the Frame's Roy radio.
//
// The Nice Touch service runs the radio and publishes input and IMU orientation
// in shared memory (shared_state.h). This driver exposes that as an
// Touch-compatible controller. XRService provides optical poses for both
// controllers, with a headset-anchored elbow model as the fallback.

#include <openvr_driver.h>

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <mutex>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "../../evpr/tracking.h"
#include "input_profile.h"
#include "camera_fix.h"
#include "exposure_tap.h"
#include "qtap.h"
#include "queue_share.h"
#include "shared_state.h"
#include "xr_feed.h"

using namespace vr;

namespace nice_touch {
namespace {

constexpr const char *kSection = "driver_nice_touch";
constexpr double kServiceDeadSeconds = 3.0;
constexpr double kXrPoseMaxAge = 0.1;
// Quest 3's Touch Plus predictor rejects queries further than this past the sample.
constexpr double kQuestMaxPredict = 0.2;
// and limits the linear acceleration it extrapolates with to this magnitude (m/s^2).
constexpr double kQuestMaxAcceleration = 140.0;
constexpr double kGravity = 9.80665;
// IMU samples handed to XRService per driver tick: Touch Plus sends one every ~2 ms.
constexpr int kImuPushesPerTick = 2;
// Hardware ID copied from a Frame controller. XRService receives the hand in
// the config and routes each controller's data by its SteamVR device index.
constexpr uint64_t kXrHwid = 0x1008010000030001ull;
constexpr const char *kDeviceReport = "/dev/shm/nice-touch-devices.json";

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

// Pose of SteamVR's right Touch Plus render model origin in IMU coordinates.
// Derived by aligning the calibration's LED locations and normals to the
// stock render mesh, then subtracting the calibration's IMU position.
constexpr HmdQuaternion_t kRightImuFromRenderRotation{
    evpr::kRightRotation[0], evpr::kRightRotation[1], evpr::kRightRotation[2], evpr::kRightRotation[3]};
constexpr Vec3 kRightImuFromRenderTranslation{
    evpr::kRightImuFromRender[0], evpr::kRightImuFromRender[1], evpr::kRightImuFromRender[2]};
// The left tracking geometry and render model mirror the right across X.
constexpr HmdQuaternion_t kLeftImuFromRenderRotation{
    kRightImuFromRenderRotation.w, kRightImuFromRenderRotation.x,
    -kRightImuFromRenderRotation.y, -kRightImuFromRenderRotation.z};
constexpr Vec3 kLeftImuFromRenderTranslation{
    -kRightImuFromRenderTranslation.x, kRightImuFromRenderTranslation.y, kRightImuFromRenderTranslation.z};
// MX Ink: the mx_ink render mesh origin is the tip, in the Quest calibration frame (tip toward -Z).
// The IMU frame matches the calibration axes, so the transform is the tip minus the calibration's
// ImuPosition. /tmp/nice-touch-stylus-pose overrides it for tuning: "yaw pitch roll tx ty tz"
// (degrees, metres), re-read twice a second.
constexpr Vec3 kStylusImuFromRenderTranslation{-0.00224, -0.00005, -0.081405};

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

double Norm(const Vec3 &v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

// Quest 3's motion-scaled controller predictor (docs/quest-prediction.md): the
// weights its position-enabled branch gives velocity and acceleration after an
// effective time h.
double QuestVelocityWeight(double h) {
    return h < 0.026 ? 0.9879 * h : -0.002239 + 1.142 * h - 2.616 * h * h;
}
double QuestAccelerationWeight(double h) {
    return h < 0.026 ? 0.49915 * h * h : 0.0002635 + 0.00226 * h + 0.02242 * h * h;
}

// This driver's resources directory, or "" if it cannot be found.
std::string ResourceDir() {
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void *>(&ResourceDir), &info) || !info.dli_fname) return "";
    std::string path = info.dli_fname;  // .../nice_touch/bin/linuxarm64/driver_nice_touch.so
    for (int i = 0; i < 3; ++i) path = path.substr(0, path.rfind('/'));
    return path + "/resources";
}

// Text of a file under this driver's resources directory, or "" if it cannot be read.
std::string ReadResource(const char *relative) {
    std::ifstream file(ResourceDir() + "/" + relative);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

// SteamVR's installation root, from vrserver's path (<root>/bin/linuxarm64/vrserver).
std::string SteamVrRoot() {
    char exe[4096];
    const ssize_t size = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (size <= 0) return "/opt/steamvr";
    std::string path(exe, size);
    for (int i = 0; i < 3 && path.rfind('/') != std::string::npos; ++i) path = path.substr(0, path.rfind('/'));
    return path.empty() ? "/opt/steamvr" : path;
}

// The render model to show for one hand. SteamVR's dashboard laser starts at the model's "tip"
// component, which Valve's Touch Plus model puts 1.67 cm toward the inside of the hand (issue #5).
// This writes a copy of that model, its files linked, with the tip moved `inward` metres from the
// controller's centre line and, if given, tilted down by `tilt` degrees. The default, 0.7 cm, is where the
// model's openxr_aim pose (Meta's own pointer) starts; the centre line looked too far out. Falls back to the stock model.
std::string RenderModel(bool right, float inward, float tilt) {
    const std::string side = right ? "right" : "left";
    const std::string stock = "oculus_quest_plus_controller_" + side, name = "nice_touch_plus_" + side;
    const std::string from = SteamVrRoot() + "/resources/rendermodels/" + stock;
    const std::string resources = ResourceDir(), to = resources + "/rendermodels/" + name;
    try {
        if (resources.empty()) throw std::runtime_error("driver directory not found");
        std::ifstream source(from + "/" + stock + ".json");
        if (!source) throw std::runtime_error("cannot read " + from);
        auto model = nlohmann::json::parse(source);
        auto &tip = model.at("components").at("tip").at("component_local");
        tip.at("origin").at(0) = right ? -inward : inward;
        if (std::isfinite(tilt)) tip.at("rotate_xyz").at(0) = -tilt;
        mkdir((resources + "/rendermodels").c_str(), 0755);
        if (mkdir(to.c_str(), 0755) != 0 && errno != EEXIST) throw std::runtime_error("cannot create " + to);
        DIR *dir = opendir(from.c_str());
        if (!dir) throw std::runtime_error("cannot list " + from);
        while (const dirent *entry = readdir(dir)) {
            const std::string file = entry->d_name;
            if (file == "." || file == ".." || file == stock + ".json") continue;
            const std::string link = to + "/" + file;
            unlink(link.c_str());
            if (symlink((from + "/" + file).c_str(), link.c_str()) != 0) {
                closedir(dir);
                throw std::runtime_error("cannot link " + link);
            }
        }
        closedir(dir);
        const std::string temp = to + "/." + name + ".json.tmp";
        {
            std::ofstream out(temp, std::ios::trunc);
            out << model.dump(2) << '\n';
            if (!out.flush()) throw std::runtime_error("cannot write " + temp);
        }
        if (rename(temp.c_str(), (to + "/" + name + ".json").c_str()) != 0) throw std::runtime_error("cannot write model");
        return "{nice_touch}" + name;
    } catch (const std::exception &error) {
        Log("nice_touch: using the stock %s render model: %s\n", side.c_str(), error.what());
        return stock;
    }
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
    TouchPlusController(bool right, uint64_t serial, ArmModel arm, double recenter_hold, std::string xr_config,
                        std::string render_model, InputProfile profile)
        : serial_id_(serial), right_(right), profile_(profile), arm_(arm), recenter_hold_(recenter_hold),
          xr_config_(std::move(xr_config)), render_model_(std::move(render_model)) {
        char text[64];
        snprintf(text, sizeof(text), profile_.stylus ? "Stylus-%016llx" : "TouchPlus-%016llx",
                 static_cast<unsigned long long>(serial));
        serial_ = text;
        // Only the geometry is shared. XRService gets the ID of this controller.
        const auto token = xr_config_.find("@SERIAL@");
        if (token != std::string::npos) xr_config_.replace(token, 8, serial_.substr(serial_.size() - 16));
    }

    const char *Serial() const { return serial_.c_str(); }
    uint64_t SerialId() const { return serial_id_; }
    bool OwnsHaptic(const VREvent_HapticVibration_t &event) const {
        return haptic_ != k_ulInvalidInputComponentHandle && event.componentHandle == haptic_;
    }

    EVRInitError Activate(uint32_t object_id) override {
        object_id_ = object_id;
        PropertyContainerHandle_t props = VRProperties()->TrackedDeviceToPropertyContainer(object_id);
        VRProperties()->SetStringProperty(props, Prop_TrackingSystemName_String, "nice_touch");
        VRProperties()->SetStringProperty(props, Prop_ManufacturerName_String, profile_.stylus ? "Logitech" : "Oculus");
        VRProperties()->SetStringProperty(props, Prop_ModelNumber_String,
                                          profile_.stylus ? "MX Ink"
                                          : right_ ? "Touch Plus (Right Controller)" : "Touch Plus (Left Controller)");
        VRProperties()->SetStringProperty(props, Prop_SerialNumber_String, serial_.c_str());
        VRProperties()->SetStringProperty(props, Prop_RenderModelName_String, render_model_.c_str());
        VRProperties()->SetStringProperty(props, Prop_ControllerType_String, profile_.Type());
        VRProperties()->SetStringProperty(props, Prop_InputProfilePath_String, profile_.Path());
        VRProperties()->SetStringProperty(props, Prop_RegisteredDeviceType_String, profile_.Registered(right_));
        VRProperties()->SetInt32Property(props, Prop_ControllerRoleHint_Int32,
                                         right_ ? TrackedControllerRole_RightHand : TrackedControllerRole_LeftHand);
        VRProperties()->SetInt32Property(props, Prop_DeviceClass_Int32, TrackedDeviceClass_Controller);
        VRProperties()->SetBoolProperty(props, Prop_DeviceIsWireless_Bool, true);
        VRProperties()->SetBoolProperty(props, Prop_DeviceProvidesBatteryStatus_Bool, true);
        VRProperties()->SetBoolProperty(props, Prop_DeviceCanPowerOff_Bool, false);
        VRProperties()->SetBoolProperty(props, Prop_Identifiable_Bool, false);

        IVRDriverInput *input = VRDriverInput();
        input->CreateBooleanComponent(props, (profile_.Face(right_, true) + "/click").c_str(), &a_click_);
        input->CreateBooleanComponent(props, (profile_.Face(right_, true) + "/touch").c_str(), &a_touch_);
        input->CreateBooleanComponent(props, (profile_.Face(right_, false) + "/click").c_str(), &b_click_);
        input->CreateBooleanComponent(props, (profile_.Face(right_, false) + "/touch").c_str(), &b_touch_);
        input->CreateBooleanComponent(props, "/input/system/click", &system_click_);
        input->CreateBooleanComponent(props, "/input/system/touch", &system_touch_);
        if (!profile_.frame) {
            input->CreateBooleanComponent(props, "/input/dashboard/click", &dashboard_click_);
            input->CreateBooleanComponent(props, "/input/screenshot/click", &screenshot_click_);
        }
        if (profile_.grip_click) input->CreateBooleanComponent(props, "/input/grip/click", &grip_click_);
        input->CreateBooleanComponent(props, (profile_.Stick() + "/click").c_str(), &stick_click_);
        input->CreateBooleanComponent(props, (profile_.Stick() + "/touch").c_str(), &stick_touch_);
        input->CreateScalarComponent(props, (profile_.Stick() + "/x").c_str(), &stick_x_, VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided);
        input->CreateScalarComponent(props, (profile_.Stick() + "/y").c_str(), &stick_y_, VRScalarType_Absolute, VRScalarUnits_NormalizedTwoSided);
        input->CreateScalarComponent(props, "/input/trigger/value", &trigger_value_, VRScalarType_Absolute, VRScalarUnits_NormalizedOneSided);
        input->CreateBooleanComponent(props, "/input/trigger/click", &trigger_click_);
        input->CreateBooleanComponent(props, "/input/trigger/touch", &trigger_touch_);
        input->CreateScalarComponent(props, "/input/grip/value", &grip_value_, VRScalarType_Absolute, VRScalarUnits_NormalizedOneSided);
        input->CreateBooleanComponent(props, "/input/grip/touch", &grip_touch_);
        input->CreateBooleanComponent(props, "/input/thumbrest/touch", &thumbrest_touch_);
        for (auto &source : proximity_) {
            if (profile_.frame) break;
            const char *path = right_ ? source.right_path : source.left_path;
            EVRInputError error = input->CreateBooleanComponent(props, path, &source.handle);
            if (error != VRInputError_None) {
                source.handle = k_ulInvalidInputComponentHandle;
                Log("nice_touch: could not create %s (%d)\n", path, error);
            }
        }
        input->CreateHapticComponent(props, "/output/haptic", &haptic_);
        Log("nice_touch: activated %s as device %u\n", serial_.c_str(), object_id);
        return VRInitError_None;
    }

    void Deactivate() override {
        haptic_ = k_ulInvalidInputComponentHandle;
        feed_.Abandon();
        had_input_ = false;
        system_down_ = false;
        menu_used_trigger_ = false;
        dashboard_until_ = 0;
        screenshot_until_ = 0;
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

    void LoadStylusTune(double now) {
        if (now < next_stylus_tune_) return;
        next_stylus_tune_ = now + 0.5;
        double yaw = 0, pitch = 0, roll = 0;
        Vec3 t = kStylusImuFromRenderTranslation;
        if (FILE *f = std::fopen("/tmp/nice-touch-stylus-pose", "r")) {
            double v[6];
            if (std::fscanf(f, "%lf %lf %lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) {
                yaw = v[0], pitch = v[1], roll = v[2];
                t = {v[3], v[4], v[5]};
            }
            std::fclose(f);
        }
        const double d = 3.14159265358979323846 / 180;
        Quat q = Multiply(Multiply(YawRotation(yaw * d), Quat{std::cos(pitch * d / 2), std::sin(pitch * d / 2), 0, 0}),
                          Quat{std::cos(roll * d / 2), 0, 0, std::sin(roll * d / 2)});
        stylus_rotation_ = {q.w, q.x, q.y, q.z};
        stylus_translation_ = t;
    }

    void Update(const SharedState *state, double now, bool trigger_down,
                bool either_trigger_down, bool trigger_pressed, const evpr::Measurement &estimate) {
        if (object_id_ == k_unTrackedDeviceIndexInvalid) return;
        bool connected = state && LinkLive(*state, now);
        bool oriented = connected && ImuLive(*state, now) && (state->flags & kOrientationValid);

        DriverPose_t pose{};
        pose.qWorldFromDriverRotation.w = 1;
        pose.qDriverFromHeadRotation.w = 1;
        pose.deviceIsConnected = connected;
        pose.poseIsValid = oriented;
        pose.result = oriented ? TrackingResult_Running_OK : TrackingResult_Running_OutOfRange;
        pose.willDriftInYaw = true;
        pose.shouldApplyHeadModel = false;

        if (connected) {
            FeedXr(*state, now);
        } else if (feed_.Connected()) {
            optical_pose_ = {};
            camera_fix_.Reset();
            if (now >= next_event_retry_) {
                next_event_retry_ = now + 0.25;
                feed_.SetConnected(false);
            }
        }
        // XRService's pose can flip or run away when few LEDs face the cameras: don't follow it then (issue #9).
        bool optical = connected && !camera_fix_.Lost() && ApplyOpticalPose(pose, now);
        if (!connected || !oriented) has_hold_ = false;
        if (optical && oriented) {
            // Remember where XRService last saw the controller, and the turn from the
            // IMU's orientation onto the optical one, to hold the pose if tracking drops.
            Quat sensor{state->orientation[0], state->orientation[1], state->orientation[2], state->orientation[3]};
            Quat seen{pose.qRotation.w, pose.qRotation.x, pose.qRotation.y, pose.qRotation.z};
            hold_offset_ = Multiply(seen, {sensor.w, -sensor.x, -sensor.y, -sensor.z});
            for (int i = 0; i < 3; ++i) hold_position_[i] = pose.vecPosition[i];
            fallback_.Optical(now + pose.poseTimeOffset, hold_position_);
            has_hold_ = true;
        }
        bool held = oriented && !optical && has_hold_;
        if (!has_hold_) fallback_.Reset();
        else if (estimate.serial == serial_id_ && estimate.hand == unsigned(right_)) {
            fallback_.Observe(estimate, now, optical, {hold_position_[0], hold_position_[1], hold_position_[2]});
            if (held && fallback_.Take(hold_position_) && now >= next_evpr_log_) {
                next_evpr_log_ = now + 2;
                Log("nice_touch: following EVPR for %s, %.1f ms old, sigma %.1f mm\n",
                    serial_.c_str(), (now - estimate.time) * 1000, estimate.sigma * 1000);
            }
        }
        if (optical != was_optical_) {
            if (optical) {
                Log("nice_touch: publishing XRService pose for %s at %.3f %.3f %.3f\n",
                    serial_.c_str(), pose.vecPosition[0], pose.vecPosition[1], pose.vecPosition[2]);
            } else {
                Log("nice_touch: %s not following XRService's pose: %s%s\n", serial_.c_str(),
                    camera_fix_.Lost() ? camera_fix_.Reason() : "it expired", held ? "; holding its last position" : "");
            }
            was_optical_ = optical;
        }
        if (held) {
            // Keep turning with the IMU at the latest accepted optical or EVPR position.
            Quat sensor{state->orientation[0], state->orientation[1], state->orientation[2], state->orientation[3]};
            Quat rotation = Multiply(hold_offset_, sensor);
            pose.qRotation = {rotation.w, rotation.x, rotation.y, rotation.z};
            for (int i = 0; i < 3; ++i) pose.vecPosition[i] = hold_position_[i];
            // Quest's predictor with no linear velocity: rotation scaled by min(1, 2.75 |w|).
            Vec3 omega = Rotate(hold_offset_, {state->angular_velocity[0], state->angular_velocity[1], state->angular_velocity[2]});
            double scale = std::min(1.0, 2.75 * Norm(omega));
            pose.vecAngularVelocity[0] = omega.x * scale;
            pose.vecAngularVelocity[1] = omega.y * scale;
            pose.vecAngularVelocity[2] = omega.z * scale;
            pose.poseTimeOffset = state->sample_time - now;
            pose.willDriftInYaw = false;
        } else if (oriented && !optical) {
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
        if (pose.poseIsValid) {
            // SteamVR predicts the IMU pose before applying the local transform.
            if (profile_.stylus) {
                LoadStylusTune(now);
                pose.qDriverFromHeadRotation = stylus_rotation_;
                pose.vecDriverFromHeadTranslation[0] = stylus_translation_.x;
                pose.vecDriverFromHeadTranslation[1] = stylus_translation_.y;
                pose.vecDriverFromHeadTranslation[2] = stylus_translation_.z;
            } else {
                pose.qDriverFromHeadRotation = right_ ? kRightImuFromRenderRotation : kLeftImuFromRenderRotation;
                const Vec3 &translation = right_ ? kRightImuFromRenderTranslation : kLeftImuFromRenderTranslation;
                pose.vecDriverFromHeadTranslation[0] = translation.x;
                pose.vecDriverFromHeadTranslation[1] = translation.y;
                pose.vecDriverFromHeadTranslation[2] = translation.z;
            }
        }
        was_oriented_ = oriented && !optical && !held;
        {
            std::lock_guard<std::mutex> lock(pose_mutex_);
            pose_ = pose;
        }
        VRServerDriverHost()->TrackedDevicePoseUpdated(object_id_, pose, sizeof(pose));

        if (connected) {
            UpdateInput(*state, now, trigger_down);
            if (!profile_.frame) UpdateSystemShortcuts(state->buttons & kButtonSystem, either_trigger_down, trigger_pressed, now);
        } else if (had_input_) {
            SharedState released{};
            released.heartbeat = now;
            UpdateInput(released, now, false);
            menu_used_trigger_ = false;
            dashboard_until_ = 0;
            screenshot_until_ = 0;
            if (!profile_.frame) {
                VRDriverInput()->UpdateBooleanComponent(dashboard_click_, false, 0);
                VRDriverInput()->UpdateBooleanComponent(screenshot_click_, false, 0);
            }
        }
        system_down_ = connected && (state->buttons & kButtonSystem);
        had_input_ = connected;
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
            if (xr_config_.empty() || now < next_feed_start_) return;
            next_feed_start_ = now + 1.0;
            if (!feed_.Start(object_id_, kXrHwid, xr_config_, state.flags & kRoyShared)) return;
            last_imu_timestamp_ = state.imu_timestamp - 1;
            imu_next_ = state.imu_written ? state.imu_written - 1 : 0;
        } else if (!feed_.Connected()) {
            if (now < next_event_retry_) return;
            next_event_retry_ = now + 0.25;
            if (!feed_.SetConnected(true)) return;
            last_imu_timestamp_ = state.imu_timestamp - 1;
            imu_next_ = state.imu_written ? state.imu_written - 1 : 0;
        }
        const char *config_path = right_ ? "/tmp/nice-touch-xrconfig" : "/tmp/nice-touch-xrconfig-left";
        if (access(config_path, F_OK) == 0) {
            // Diagnostic: resend the connect event with this config.
            std::ifstream file(config_path);
            std::stringstream text;
            text << file.rdbuf();
            unlink(config_path);
            feed_.Resend(text.str());
        }
        if (state.imu_written) {
            PushImuRing(state);
        } else if (state.imu_timestamp && state.imu_timestamp != last_imu_timestamp_) {
            // A service without the IMU ring: only the newest sample.
            last_imu_timestamp_ = state.imu_timestamp;
            feed_.PushImu(state.sample_time + MonotonicToRaw(), state.accel, state.gyro);
        }
        XrPose latest{};
        if (feed_.ReadPose(&latest) && CameraFix::Valid(latest)) {
            optical_pose_ = latest;
            camera_fix_.Observe(latest);
        }
    }

    // Hands XRService every IMU sample in order. The data queue is only four blocks
    // deep, so a few go each tick (2 ms) rather than a whole batch at once.
    void PushImuRing(const SharedState &state) {
        uint32_t written = state.imu_written;
        if (written < imu_next_) imu_next_ = written;  // the service restarted
        if (written - imu_next_ > kImuRing) imu_next_ = written - kImuRing;
        for (int pushed = 0; imu_next_ != written && pushed < kImuPushesPerTick; ++imu_next_) {
            const ImuRecord &record = state.imu[imu_next_ % kImuRing];
            if (!(record.time > last_imu_time_)) continue;
            last_imu_time_ = record.time;
            feed_.PushImu(record.time + MonotonicToRaw(), record.accel, record.gyro);
            ++pushed;
        }
    }

    bool ApplyOpticalPose(DriverPose_t &pose, double now) {
        const XrPose &xr = optical_pose_;
        double age = now + MonotonicToRaw() - xr.time;
        if (!feed_.Connected() || !std::isfinite(age) || age < -0.02 || age > kXrPoseMaxAge) return false;
        const double *q = xr.q;
        double norm = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (!xr.time) return false;

        // driver_cv's queue reader maps XRService world to SteamVR with a
        // 180-degree rotation about +X. The angular rate is in the body frame.
        pose.qRotation = {-q[1] / norm, q[0] / norm, -q[3] / norm, q[2] / norm};
        Vec3 velocity{xr.velocity[0], -xr.velocity[1], -xr.velocity[2]};
        Vec3 omega{xr.angular_velocity[0], xr.angular_velocity[1], xr.angular_velocity[2]};
        Vec3 acceleration = KinematicAcceleration(xr, norm);
        double magnitude = Norm(acceleration);
        if (magnitude > kQuestMaxAcceleration) {
            double scale = kQuestMaxAcceleration / magnitude;
            acceleration = {acceleration.x * scale, acceleration.y * scale, acceleration.z * scale};
        }
        for (int i = 0; i < 3; ++i) pose.vecPosition[i] = (i == 0 ? 1.0 : -1.0) * xr.position[i];

        // SteamVR extrapolates linearly from the sample to the time it is asked for.
        // Quest instead slows the extrapolation when the controller is nearly still and
        // bends it off at long horizons. Give SteamVR the rates that land on Quest's
        // prediction at the horizon SteamVR will use: the sample's age plus its lead.
        double dt = age + PredictionLead();
        double scale = std::min(1.0, 2.75 * (Norm(omega) + 5 * Norm(velocity)));
        Vec3 linear{}, angular{};
        if (dt <= kQuestMaxPredict) {
            // The rotation increment exp(omega * scale * dt) is linear in dt, so it is exact at any horizon.
            angular = {omega.x * scale, omega.y * scale, omega.z * scale};
            double h = scale * std::max(dt, 1e-3);
            double wv = QuestVelocityWeight(h) / std::max(dt, 1e-3);
            double wa = QuestAccelerationWeight(h) / std::max(dt, 1e-3);
            linear = {velocity.x * wv + acceleration.x * wa, velocity.y * wv + acceleration.y * wa,
                      velocity.z * wv + acceleration.z * wa};
        }
        // Past Quest's 200 ms limit the rates stay zero: hold the sample's pose.
        pose.vecVelocity[0] = linear.x;
        pose.vecVelocity[1] = linear.y;
        pose.vecVelocity[2] = linear.z;
        pose.vecAngularVelocity[0] = angular.x;
        pose.vecAngularVelocity[1] = angular.y;
        pose.vecAngularVelocity[2] = angular.z;
        pose.poseTimeOffset = -age;
        pose.poseIsValid = true;
        pose.result = TrackingResult_Running_OK;
        pose.willDriftInYaw = false;

        if (now >= next_prediction_log_) {
            next_prediction_log_ = now + 2.0;
            Vec3 raw{xr.acceleration[0], xr.acceleration[1], xr.acceleration[2]};
            Quat orientation{q[0] / norm, q[1] / norm, q[2] / norm, q[3] / norm};
            Vec3 world = Rotate(orientation, raw);
            Log("nice_touch: %s prediction dt %.4f (lead %.4f) scale %.3f |v| %.3f |w| %.3f "
                "accel raw %.2f %.2f %.2f |%.2f| rotated %.2f %.2f %.2f kinematic %.2f %.2f %.2f\n",
                serial_.c_str(), dt, PredictionLead(), scale, Norm(velocity), Norm(omega), raw.x, raw.y, raw.z,
                Norm(raw), world.x, world.y, world.z, acceleration.x, acceleration.y, acceleration.z);
        }
        return true;
    }

    // XRService reports the accelerometer's specific force, gravity included, in
    // the controller's frame. Quest extrapolates with the acceleration of the
    // motion itself. Rotate it into XRService world, take gravity off, and map
    // it to SteamVR like the velocity.
    static Vec3 KinematicAcceleration(const XrPose &xr, double norm) {
        Quat orientation{xr.q[0] / norm, xr.q[1] / norm, xr.q[2] / norm, xr.q[3] / norm};
        Vec3 world = Rotate(orientation, {xr.acceleration[0], xr.acceleration[1], xr.acceleration[2]});
        world.y += kGravity;  // XRService world is -Y up: at rest the rotated reading is (0, -g, 0).
        return {world.x, -world.y, -world.z};
    }

    // Seconds SteamVR predicts ahead of the newest pose: the compositor's
    // running start before vsync, one frame, then vsync to photons.
    double PredictionLead() {
        if (prediction_lead_ > 0) return prediction_lead_;
        PropertyContainerHandle_t hmd = VRProperties()->TrackedDeviceToPropertyContainer(k_unTrackedDeviceIndex_Hmd);
        ETrackedPropertyError err = TrackedProp_Success;
        float frequency = VRProperties()->GetFloatProperty(hmd, Prop_DisplayFrequency_Float, &err);
        if (err != TrackedProp_Success || !(frequency > 10)) return 0.03;
        float photons = VRProperties()->GetFloatProperty(hmd, Prop_SecondsFromVsyncToPhotons_Float, &err);
        if (err != TrackedProp_Success || !(photons >= 0 && photons < 0.1)) photons = 0;
        prediction_lead_ = 0.003 + 1.0 / frequency + photons;
        Log("nice_touch: prediction lead %.4f s (%.1f Hz, vsync to photons %.4f s)\n", prediction_lead_, frequency,
            photons);
        return prediction_lead_;
    }

    void UpdateSystemShortcuts(bool system, bool either_trigger_down, bool trigger_pressed, double now) {
        // Keep synthetic clicks visible across SteamVR input updates.
        constexpr double kShortcutClickSeconds = 0.05;
        if (system && trigger_pressed) screenshot_until_ = now + kShortcutClickSeconds;
        // Wait for release so a trigger press can cancel the dashboard toggle.
        if (system || system_down_) menu_used_trigger_ |= either_trigger_down;
        if (system && !system_down_) dashboard_until_ = 0;
        if (!system && system_down_) {
            if (!menu_used_trigger_) dashboard_until_ = now + kShortcutClickSeconds;
            menu_used_trigger_ = false;
        }
        VRDriverInput()->UpdateBooleanComponent(dashboard_click_, now < dashboard_until_, 0);
        VRDriverInput()->UpdateBooleanComponent(screenshot_click_, now < screenshot_until_, 0);
    }

    void UpdateInput(const SharedState &state, double now, bool trigger_down) {
        IVRDriverInput *input = VRDriverInput();
        double time_offset = InputTime(state, now) - now;
        bool system = state.buttons & kButtonSystem;
        input->UpdateBooleanComponent(a_click_, state.buttons & kButtonA, time_offset);
        input->UpdateBooleanComponent(a_touch_, (state.touches & kTouchA) || (state.buttons & kButtonA), time_offset);
        input->UpdateBooleanComponent(b_click_, state.buttons & kButtonB, time_offset);
        input->UpdateBooleanComponent(b_touch_, (state.touches & kTouchB) || (state.buttons & kButtonB), time_offset);
        input->UpdateBooleanComponent(system_click_, system, time_offset);
        input->UpdateBooleanComponent(system_touch_, system, time_offset);
        input->UpdateBooleanComponent(stick_click_, state.buttons & kButtonStick, time_offset);
        input->UpdateBooleanComponent(stick_touch_, (state.touches & kTouchStick) || (state.buttons & kButtonStick), time_offset);
        input->UpdateScalarComponent(stick_x_, state.stick_x, time_offset);
        input->UpdateScalarComponent(stick_y_, state.stick_y, time_offset);
        input->UpdateScalarComponent(trigger_value_, state.trigger, time_offset);
        input->UpdateBooleanComponent(trigger_click_, trigger_down, time_offset);
        input->UpdateBooleanComponent(trigger_touch_, (state.touches & kTouchTrigger) || state.trigger > 0.05f, time_offset);
        if (profile_.grip_click) input->UpdateBooleanComponent(grip_click_, state.grip > .85f, time_offset);
        input->UpdateScalarComponent(grip_value_, state.grip, time_offset);
        input->UpdateBooleanComponent(grip_touch_, (state.touches & kTouchGrip) || state.grip > 0.05f, time_offset);
        input->UpdateBooleanComponent(thumbrest_touch_, state.touches & kTouchThumbrest, time_offset);
        for (const auto &source : proximity_) {
            if (source.handle != k_ulInvalidInputComponentHandle) {
                input->UpdateBooleanComponent(source.handle, (state.proximity & source.bit) != 0, time_offset);
            }
        }

        if (system && !system_down_) system_since_ = now;
        if (system && !recentered_this_hold_ && now - system_since_ >= recenter_hold_) {
            recenter_requested_ = true;
            recentered_this_hold_ = true;
        }
        if (!system) recentered_this_hold_ = false;
    }

    uint64_t serial_id_;
    bool right_;
    InputProfile profile_;
    HmdQuaternion_t stylus_rotation_{1, 0, 0, 0};
    Vec3 stylus_translation_ = kStylusImuFromRenderTranslation;
    double next_stylus_tune_ = 0;
    ArmModel arm_;
    double recenter_hold_;
    std::string serial_;
    std::string xr_config_;
    std::string render_model_;
    XrFeed feed_;
    double next_feed_start_ = 0;
    double next_event_retry_ = 0;
    uint32_t last_imu_timestamp_ = 0;
    uint32_t imu_next_ = 0;      // next IMU ring sample to push
    double last_imu_time_ = 0;   // time of the last sample pushed
    XrPose optical_pose_{};
    CameraFix camera_fix_;
    evpr::Fallback fallback_;
    double next_evpr_log_ = 0;
    double prediction_lead_ = 0;
    bool has_hold_ = false;
    Quat hold_offset_;
    double hold_position_[3] = {};
    double next_prediction_log_ = 0;
    bool was_optical_ = false;
    uint32_t object_id_ = k_unTrackedDeviceIndexInvalid;
    std::mutex pose_mutex_;
    DriverPose_t pose_{};
    Quat yaw_offset_;
    bool was_oriented_ = false;
    bool had_input_ = false;
    std::atomic<bool> recenter_requested_{false};
    bool system_down_ = false;
    bool menu_used_trigger_ = false;
    double dashboard_until_ = 0;
    double screenshot_until_ = 0;
    bool recentered_this_hold_ = false;
    double system_since_ = 0;
    uint32_t battery_ = 255;
    VRInputComponentHandle_t a_click_{}, a_touch_{}, b_click_{}, b_touch_{}, system_click_{}, system_touch_{};
    VRInputComponentHandle_t dashboard_click_{}, screenshot_click_{};
    VRInputComponentHandle_t stick_click_{}, stick_touch_{}, stick_x_{}, stick_y_{};
    VRInputComponentHandle_t trigger_value_{}, trigger_click_{}, trigger_touch_{};
    VRInputComponentHandle_t grip_value_{}, grip_click_{}, grip_touch_{}, thumbrest_touch_{}, haptic_{};
    struct ProximitySource {
        uint32_t bit;
        const char *right_path;
        const char *left_path;
        VRInputComponentHandle_t handle = k_ulInvalidInputComponentHandle;
    };
    ProximitySource proximity_[6] = {
        {kTouchA, "/input/a_proximity/touch", "/input/x_proximity/touch"},
        {kTouchB, "/input/b_proximity/touch", "/input/y_proximity/touch"},
        {kTouchStick, "/input/joystick_proximity/touch", "/input/joystick_proximity/touch"},
        {kTouchThumbrest, "/input/thumbrest_proximity/touch", "/input/thumbrest_proximity/touch"},
        {kTouchTrigger, "/input/trigger_proximity/touch", "/input/trigger_proximity/touch"},
        {kTouchGrip, "/input/grip_proximity/touch", "/input/grip_proximity/touch"},
    };
};

class Provider : public IServerTrackedDeviceProvider {
public:
    EVRInitError Init(IVRDriverContext *context) override {
        VR_INIT_SERVER_DRIVER_CONTEXT(context);
        QtapInstall(context);
        EVRSettingsError error = VRSettingsError_None;
        bool share_queues = VRSettings()->GetBool(kSection, "shareControllerQueues", &error);
        if (share_queues || error != VRSettingsError_None) QueueShareInstall(context);
        XrFetchInterfaces();
        char path[256] = "/dev/shm/nice-touch-right";
        error = VRSettingsError_None;
        VRSettings()->GetString(kSection, "stateFile", path, sizeof(path), &error);
        arm_.elbow_right = Setting("elbowRight", arm_.elbow_right);
        arm_.elbow_down = Setting("elbowDown", arm_.elbow_down);
        arm_.elbow_forward = Setting("elbowForward", arm_.elbow_forward);
        arm_.forearm = Setting("forearmLength", arm_.forearm);
        recenter_hold_ = Setting("recenterHoldSeconds", 1.0);
        const float laser_inward = Setting("laserInward", 0.007), laser_tilt = Setting("laserTilt", NAN);
        const char *home = std::getenv("HOME");
        profile_ = {};
        if (home && access((std::string(home) + "/.local/state/nice-touch/steam-link").c_str(), F_OK) == 0) {
            try {
                std::ifstream file(SteamVrRoot() + "/drivers/frame_controller/resources/input/frame_controller_profile.json");
                profile_ = InputProfile::Frame(nlohmann::json::parse(file));
                Log("nice_touch: Steam Link mode, using the stock Frame input profile and system button\n");
            } catch (const std::exception &e) {
                Log("nice_touch: cannot use Steam Link profile: %s\n", e.what());
            }
        }
        right_.render_model = profile_.frame ? "oculus_quest_plus_controller_right" : RenderModel(true, laser_inward, laser_tilt);
        left_.render_model = profile_.frame ? "oculus_quest_plus_controller_left" : RenderModel(false, laser_inward, laser_tilt);
        stylus_.render_model = profile_.frame ? right_.render_model : "{nice_touch}/rendermodels/mx_ink";
        right_.reader = std::make_unique<StateReader>(path);
        left_.reader = std::make_unique<StateReader>("/dev/shm/nice-touch-left");
        stylus_.reader = std::make_unique<StateReader>("/dev/shm/nice-touch-stylus");
        stylus_.stylus = true;
        const char *runtime = std::getenv("XDG_RUNTIME_DIR");
        std::string haptic_path = runtime && *runtime ? runtime : "/run/user/" + std::to_string(getuid());
        haptic_path += "/nice-touch/haptics.sock";
        if (haptic_path.size() < sizeof(haptic_address_.sun_path)) {
            haptic_address_.sun_family = AF_UNIX;
            std::memcpy(haptic_address_.sun_path, haptic_path.c_str(), haptic_path.size() + 1);
            haptic_socket_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        }
        if (haptic_socket_ < 0) Log("nice_touch: could not open haptic output\n");
        bool constellation = VRSettings()->GetBool(kSection, "constellationTracking", &error);
        if (constellation || error != VRSettingsError_None) {
            right_.xr_config = ReadResource("config/touch_plus_right.json");
            left_.xr_config = ReadResource("config/touch_plus_left.json");
            stylus_.xr_config = ReadResource("config/stylus.json");
            Log("nice_touch: xrservice feed enabled, right config %zu bytes, left config %zu bytes\n",
                right_.xr_config.size(), left_.xr_config.size());
        }
        const auto socket_path = evpr::SocketPath();
        sockaddr_un address{};
        if (socket_path.size() < sizeof(address.sun_path)) {
            address.sun_family = AF_UNIX;
            std::memcpy(address.sun_path, socket_path.c_str(), socket_path.size() + 1);
            evpr_fd_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (evpr_fd_ >= 0) {
                unlink(address.sun_path);
                if (bind(evpr_fd_, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0) {
                    close(evpr_fd_);
                    evpr_fd_ = -1;
                }
            }
        }
        if (evpr_fd_ < 0) Log("nice_touch: EVPR input unavailable\n");
        running_ = true;
        thread_ = std::thread(&Provider::Loop, this);
        Log("nice_touch: reading controller state from %s and /dev/shm/nice-touch-left\n", path);
        return VRInitError_None;
    }

    void Cleanup() override {
        running_ = false;
        if (thread_.joinable()) thread_.join();
        if (evpr_fd_ >= 0) {
            close(evpr_fd_);
            evpr_fd_ = -1;
            unlink(evpr::SocketPath().c_str());
        }
        if (haptic_socket_ >= 0) close(haptic_socket_);
        haptic_socket_ = -1;
        right_.reader.reset();
        left_.reader.reset();
        stylus_.reader.reset();
        ExposureTapRemove();
        QueueShareRemove();
        QtapRemove();
        unlink(kDeviceReport);
        VR_CLEANUP_SERVER_DRIVER_CONTEXT();
    }

    const char *const *GetInterfaceVersions() override { return k_InterfaceVersions; }

    void RunFrame() override {
        VREvent_t event{};
        while (VRServerDriverHost()->PollNextEvent(&event, sizeof(event))) {
            if (event.eventType == VREvent_Input_HapticVibration && haptic_socket_ >= 0) {
                const auto &effect = event.data.hapticVibration;
                for (Device *device : {&right_, &left_, &stylus_}) {
                    if (!device->active || !device->active->OwnsHaptic(effect)) continue;
                    // The MX Ink's motor is much stronger than the Touch Plus's: limit its vibrations to 0.25. A
                    // limit rather than a scale: weak pulses (the SteamVR menu's clicks) keep their strength, and
                    // strong ones (Gravity Sketch asks for 0.6-0.85) stop buzzing hard.
                    constexpr float kStylusHapticLimit = 0.25f;
                    const float amplitude =
                        device->stylus ? std::min(effect.fAmplitude, kStylusHapticLimit) : effect.fAmplitude;
                    HapticEvent packet{device->active->SerialId(),
                                       Monotonic() - std::max(0.0f, event.eventAgeSeconds),
                                       effect.fDurationSeconds, amplitude};
                    sendto(haptic_socket_, &packet, sizeof(packet), 0,
                           reinterpret_cast<const sockaddr *>(&haptic_address_), sizeof(haptic_address_));
                    break;
                }
            }
        }
        WriteDeviceReport();
        std::lock_guard<std::mutex> lock(add_mutex_);
        for (Device *device : {&right_, &left_, &stylus_}) {
            if (!device->pending) continue;
            auto *controller = device->pending.get();
            if (VRServerDriverHost()->TrackedDeviceAdded(controller->Serial(), TrackedDeviceClass_Controller, controller)) {
                device->active = std::move(device->pending);
            } else {
                Log("nice_touch: SteamVR refused %s\n", controller->Serial());
                device->pending.reset();
                device->next_add_try = Monotonic() + 1.0;
            }
        }
    }

    bool ShouldBlockStandbyMode() override { return false; }
    void EnterStandby() override {}
    void LeaveStandby() override {}

private:
    struct Device {
        std::unique_ptr<StateReader> reader;
        std::string xr_config;
        std::string render_model;
        std::unique_ptr<TouchPlusController> pending;
        std::unique_ptr<TouchPlusController> active;
        double next_add_try = 0;
        bool trigger_down = false;
        bool stylus = false;
        evpr::Measurement estimate{};
    };

    bool ReadConnectedState(Device &device, bool right, double now, SharedState &state) {
        bool connected = device.reader->Read(&state) && (state.hand != 0) == right && LinkLive(state, now);
        device.trigger_down = connected && state.trigger > (device.trigger_down ? 0.7f : 0.85f);
        return connected;
    }

    void UpdateDevice(Device &device, bool right, const SharedState *state, double now,
                      bool either_trigger_down, bool trigger_pressed) {
        TouchPlusController *active;
        {
            std::lock_guard<std::mutex> lock(add_mutex_);
            active = device.active.get();
            if (state && !active && !device.pending && now >= device.next_add_try) {
                InputProfile profile = profile_;
                profile.stylus = device.stylus;
                // RunFrame registers the device on SteamVR's thread.
                device.pending = std::make_unique<TouchPlusController>(
                    right, state->serial, arm_, recenter_hold_, device.xr_config, device.render_model, profile);
            }
        }
        if (active) active->Update(state, now, device.trigger_down, either_trigger_down, trigger_pressed, device.estimate);
        device.estimate = {};
    }

    // Every controller SteamVR knows, for the radio service's Frame/Quest switching
    // (app/frame.cpp frame_report). Runs on SteamVR's thread twice a second.
    void WriteDeviceReport() {
        double now = Monotonic();
        if (now < next_report_) return;
        next_report_ = now + 0.5;
        TrackedDevicePose_t poses[k_unMaxTrackedDeviceCount]{};
        VRServerDriverHost()->GetRawTrackedDevicePoses(0, poses, k_unMaxTrackedDeviceCount);
        std::string json;
        char head[128];
        std::snprintf(head, sizeof(head), "{\"time\":%.3f,\"input_profile\":\"%s\",\"devices\":[", now, profile_.Type());
        json = head;
        bool first = true;
        for (TrackedDeviceIndex_t i = 0; i < k_unMaxTrackedDeviceCount; ++i) {
            PropertyContainerHandle_t c = VRProperties()->TrackedDeviceToPropertyContainer(i);
            ETrackedPropertyError err = TrackedProp_Success;
            int32_t cls = VRProperties()->GetInt32Property(c, Prop_DeviceClass_Int32, &err);
            if (err != TrackedProp_Success || cls != TrackedDeviceClass_Controller) continue;
            std::string serial = VRProperties()->GetStringProperty(c, Prop_SerialNumber_String, &err);
            std::string system = VRProperties()->GetStringProperty(c, Prop_TrackingSystemName_String, &err);
            int32_t role = VRProperties()->GetInt32Property(c, Prop_ControllerRoleHint_Int32, &err);
            if (err != TrackedProp_Success) role = TrackedControllerRole_Invalid;
            bool has_battery = VRProperties()->GetBoolProperty(c, Prop_DeviceProvidesBatteryStatus_Bool, &err) &&
                               err == TrackedProp_Success;
            float battery = has_battery ? VRProperties()->GetFloatProperty(c, Prop_DeviceBatteryPercentage_Float, &err) : -1;
            if (err != TrackedProp_Success) battery = -1;
            bool charging = VRProperties()->GetBoolProperty(c, Prop_DeviceIsCharging_Bool, &err) && err == TrackedProp_Success;
            char entry[384];
            std::snprintf(entry, sizeof(entry),
                          "%s{\"index\":%u,\"class\":\"controller\",\"driver\":\"%s\",\"serial\":\"%s\",\"role\":\"%s\","
                          "\"connected\":%s,\"battery\":%s,\"charging\":%s}",
                          first ? "" : ",", i, JsonSafe(system).c_str(), JsonSafe(serial).c_str(),
                          role == TrackedControllerRole_LeftHand ? "left" : role == TrackedControllerRole_RightHand ? "right" : "",
                          poses[i].bDeviceIsConnected ? "true" : "false",
                          battery >= 0 ? std::to_string(battery).c_str() : "null", charging ? "true" : "false");
            json += entry;
            first = false;
        }
        json += "]}\n";
        std::string tmp = std::string(kDeviceReport) + ".tmp";
        if (FILE *f = std::fopen(tmp.c_str(), "w")) {
            bool ok = std::fwrite(json.data(), 1, json.size(), f) == json.size();
            ok = std::fclose(f) == 0 && ok;
            if (ok) std::rename(tmp.c_str(), kDeviceReport);
        }
    }

    static std::string JsonSafe(const std::string &text) {
        std::string out;
        for (char ch : text) {
            if (ch == '"' || ch == '\\') out += '\\';
            if (static_cast<unsigned char>(ch) >= 0x20) out += ch;
        }
        return out;
    }

    float Setting(const char *key, double fallback) {
        EVRSettingsError error = VRSettingsError_None;
        float value = VRSettings()->GetFloat(kSection, key, &error);
        return error == VRSettingsError_None ? value : static_cast<float>(fallback);
    }

    void Loop() {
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
            double now = Monotonic();
            if ((!right_.xr_config.empty() || !left_.xr_config.empty()) && !exposure_tap_ && now >= next_tap_try_) {
                exposure_tap_ = ExposureTapInstall();
                next_tap_try_ = now + 1.0;
            }
            if (exposure_tap_) ServeTimeSyncLine();
            for (int i = 0; evpr_fd_ >= 0 && i < 8; ++i) {
                evpr::Measurement m{};
                const auto n = recv(evpr_fd_, &m, sizeof m, MSG_TRUNC);
                if (n < 0) break;
                if (n == sizeof m && m.hand <= 1) (m.hand ? right_ : left_).estimate = m;
            }
            SharedState right_state{}, left_state{};
            bool right_trigger_was_down = right_.trigger_down;
            bool left_trigger_was_down = left_.trigger_down;
            bool right_connected = ReadConnectedState(right_, true, now, right_state);
            bool left_connected = ReadConnectedState(left_, false, now, left_state);
            bool either_trigger_down = right_.trigger_down || left_.trigger_down;
            bool trigger_pressed = (right_.trigger_down && !right_trigger_was_down) ||
                                   (left_.trigger_down && !left_trigger_was_down);
            UpdateDevice(right_, true, right_connected ? &right_state : nullptr, now, either_trigger_down, trigger_pressed);
            UpdateDevice(left_, false, left_connected ? &left_state : nullptr, now, either_trigger_down, trigger_pressed);
            SharedState stylus_state{};
            bool stylus_connected = ReadConnectedState(stylus_, true, now, stylus_state);
            UpdateDevice(stylus_, true, stylus_connected ? &stylus_state : nullptr, now, either_trigger_down, trigger_pressed);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    InputProfile profile_;
    Device right_, left_, stylus_;
    sockaddr_un haptic_address_{};
    int evpr_fd_ = -1;
    int haptic_socket_ = -1;
    double next_report_ = 0;
    bool exposure_tap_ = false;
    double next_tap_try_ = 0;
    ArmModel arm_;
    double recenter_hold_ = 1.0;
    std::atomic<bool> running_{false};
    std::thread thread_;
    std::mutex add_mutex_;
};

Provider g_provider;

}  // namespace
}  // namespace nice_touch

extern "C" __attribute__((visibility("default"))) void *HmdDriverFactory(const char *interface_name, int *return_code) {
    if (std::strcmp(interface_name, IServerTrackedDeviceProvider_Version) == 0) return &nice_touch::g_provider;
    if (return_code) *return_code = VRInitError_Init_InterfaceNotFound;
    return nullptr;
}
