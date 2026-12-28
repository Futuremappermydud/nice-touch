// Tells whether XRService's pose can be believed (issue #9).
//
// When a controller is turned so that few of its LEDs face the cameras, XRService keeps
// publishing a pose, with no tracking status, that can be wrong in three ways. Each shows up
// when consecutive poses are compared (a recording of Touch Plus, 2026-12-19):
//   - Wrong heading: it matches the LEDs to a pose turned about the vertical. The heading
//     flipped by 135 degrees within one 4 ms sample, which the gyro rules out.
//   - Sliding: camera and IMU disagree, so every camera frame pushes the position the same
//     way. The position moves at 0.03-0.3 m/s more than its own velocity says; below 0.025
//     when tracking is good.
//   - Coasting: no camera corrections at all, for up to 60 s of integrating the accelerometer.
// The position is compared with the velocity, not the velocity with the acceleration: the
// published acceleration still contains the bias XRService subtracts.
#pragma once

#include <algorithm>
#include <cmath>
#include <deque>

#include "xr_feed.h"

namespace nice_touch {

class CameraFix {
public:
    void Reset() { *this = CameraFix(); }

    static bool Valid(const XrPose &pose) {
        if (!(std::isfinite(pose.time) && pose.time > 0)) return false;
        double norm = 0;
        for (double v : pose.q) norm += v * v;
        if (!(norm >= .81 && norm <= 1.21)) return false;
        for (int i = 0; i < 3; ++i)
            if (!std::isfinite(pose.position[i]) || !std::isfinite(pose.velocity[i]) ||
                !std::isfinite(pose.angular_velocity[i]) || !std::isfinite(pose.acceleration[i])) return false;
        return true;
    }

    // Every pose read from XRService; repeats of the newest one are ignored.
    void Observe(const XrPose &pose) {
        if (!Valid(pose) || (has_last_ && pose.time == last_.time)) return;
        const XrPose before = last_;
        const double dt = has_last_ ? pose.time - before.time : 0;
        last_ = pose;
        if (!has_last_ || !(dt > 0 && dt < kMaxGap)) {  // first pose, or the stream restarted
            Restart(pose);
            return;
        }
        Turn(before, pose, dt);

        Sample sample{pose.time, dt, {}};
        double change = 0;  // of the acceleration, which bounds the integration error
        double residual = 0;
        for (int i = 0; i < 3; ++i) {
            sample.slip[i] = pose.position[i] - before.position[i] - (before.velocity[i] + pose.velocity[i]) * 0.5 * dt;
            residual += sample.slip[i] * sample.slip[i];
            const double a = (pose.velocity[i] - before.velocity[i]) / dt;
            change += (a - acceleration_[i]) * (a - acceleration_[i]);
            acceleration_[i] = a;
        }
        residual = std::sqrt(residual);
        // A correction is spread over the following samples, so it decays; a new one raises it again.
        if (residual > residual_ + kFixStep + std::sqrt(change) * dt * dt / 6) {
            last_fix_ = pose.time;
            if (!lost_) Anchor(pose);
        }
        residual_ = residual;
        if (residual > kJump) {
            // Withhold the discontinuity until fresh camera corrections confirm it.
            Lose("its position jumped");
            slips_.clear();
            moved_ = 0;
        } else {
            slips_.push_back(sample);
            while (pose.time - slips_.front().time > kWindow) slips_.pop_front();
        }
        Judge(pose, dt);
    }

    // True while the pose shouldn't be followed.
    bool Lost() const { return lost_; }
    const char *Reason() const { return reason_; }

private:
    struct Sample {
        double time, dt, slip[3];
    };
    static constexpr double kMaxGap = 0.1;         // seconds
    static constexpr double kWindow = 0.8;         // seconds
    static constexpr double kRecent = 0.4;         // seconds: 12 camera frames
    static constexpr double kMinEvidence = 0.2;    // seconds of samples needed to call it good
    static constexpr double kSlideLost = 0.045;    // metres within kWindow that the velocity doesn't explain
    static constexpr double kSlideGood = 0.03;     // m/s over kRecent
    static constexpr double kFastSpeed = 1.5;      // m/s: larger corrections are normal in fast swings
    static constexpr double kJump = 0.03;          // metres in one sample
    static constexpr double kFixStep = 5e-6;       // metres
    static constexpr double kCoast = 0.3;          // seconds
    static constexpr double kDriftAllowed = 0.03;  // metres
    static constexpr double kHeadingWrong = 0.6;   // radians
    static constexpr double kHeadingSettle = 5.0;  // seconds over which small heading corrections are forgotten
    static constexpr double kProofSpeed = 0.15;    // m/s: standing still proves nothing about a heading
    static constexpr double kProofTime = 1.0;      // seconds

    void Restart(const XrPose &pose) {
        *this = CameraFix();
        last_ = pose;
        has_last_ = true;
        last_fix_ = pose.time;
        Anchor(pose);
    }
    void Anchor(const XrPose &pose) {
        for (int i = 0; i < 3; ++i) anchor_[i] = pose.position[i];
    }
    // Adds the turn about the vertical (world Y) that the angular velocity doesn't explain.
    void Turn(const XrPose &a, const XrPose &b, double dt) {
        double w[3], rate = 0;
        for (int i = 0; i < 3; ++i) w[i] = (a.angular_velocity[i] + b.angular_velocity[i]) * 0.5, rate += w[i] * w[i];
        rate = std::sqrt(rate);
        const double s = rate > 1e-9 ? std::sin(rate * dt / 2) / rate : dt / 2;
        const double step[4] = {std::cos(rate * dt / 2), w[0] * s, w[1] * s, w[2] * s};
        double expected[4], extra[4];
        Multiply(a.q, step, expected);
        const double inverse[4] = {expected[0], -expected[1], -expected[2], -expected[3]};
        Multiply(b.q, inverse, extra);
        heading_ = std::remainder(heading_ + 2 * std::atan2(extra[2], extra[0]), 2 * kPi);
    }
    static void Multiply(const double a[4], const double b[4], double out[4]) {
        out[0] = a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3];
        out[1] = a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2];
        out[2] = a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1];
        out[3] = a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0];
    }

    void Judge(const XrPose &pose, double dt) {
        double slip[3] = {}, recent[3] = {}, span = 0, speed = 0, drift = 0;
        for (const Sample &s : slips_) {
            const bool late = pose.time - s.time < kRecent;
            if (late) span += s.dt;
            for (int i = 0; i < 3; ++i) {
                slip[i] += s.slip[i];
                if (late) recent[i] += s.slip[i];
            }
        }
        for (int i = 0; i < 3; ++i) {
            speed += pose.velocity[i] * pose.velocity[i];
            drift += (pose.position[i] - anchor_[i]) * (pose.position[i] - anchor_[i]);
        }
        speed = std::sqrt(speed);
        drift = std::sqrt(drift);
        if (speed > kFastSpeed) last_fast_ = pose.time;
        const bool fast = pose.time - last_fast_ < kWindow;
        const bool good = span >= kMinEvidence && (fast || Length(recent) / span < kSlideGood);
        const bool coasting = pose.time - last_fix_ > kCoast;

        if (std::abs(heading_) > kHeadingWrong) {
            // Either this heading is wrong or the one before it was. Believe the new one only
            // after it has followed real movement without the cameras and the IMU disagreeing.
            moved_ = !good || coasting ? 0 : moved_ + (speed > kProofSpeed ? dt : 0);
            if (moved_ < kProofTime) {
                Lose("its heading flipped");
                return;
            }
            heading_ = 0;
        }
        moved_ = 0;
        if (coasting && drift > kDriftAllowed) {
            Lose("the cameras lost sight of the LEDs");
        } else if (!fast && Length(slip) > kSlideLost) {
            Lose("the cameras and the IMU disagree");
        } else if (good && !coasting) {
            lost_ = false;
            heading_ -= heading_ * dt / kHeadingSettle;
        }
    }
    static double Length(const double v[3]) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
    void Lose(const char *reason) {
        if (!lost_) reason_ = reason;
        lost_ = true;
    }

    static constexpr double kPi = 3.14159265358979323846;
    XrPose last_{};
    bool has_last_ = false, lost_ = false;
    const char *reason_ = "";
    double last_fix_ = 0, residual_ = 0, heading_ = 0, moved_ = 0, last_fast_ = -1e9;
    double anchor_[3] = {}, acceleration_[3] = {};
    std::deque<Sample> slips_;
};

}  // namespace nice_touch
