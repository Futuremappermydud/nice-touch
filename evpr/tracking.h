// Wire format and pose checks shared by the camera worker and SteamVR. All positions are
// the controller IMU in raw SteamVR metres. Times are CLOCK_MONOTONIC exposure seconds.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <unistd.h>

namespace evpr {

inline std::string SocketPath() {
    const char *runtime = std::getenv("XDG_RUNTIME_DIR");
    return (runtime && *runtime ? std::string(runtime) : "/run/user/" + std::to_string(getuid())) + "/nice-touch-evpr.sock";
}

using Position = std::array<double, 3>;
constexpr Position kRightImuFromRender{.04509, .04001, -.01954};
constexpr std::array<double, 4> kRightRotation{.90382423, .27627896, -.30992214, .10353727};

struct Measurement {
    uint64_t serial;
    double time;
    Position position;
    float rms, sigma, rotation_error;
    uint32_t hand;
};
static_assert(sizeof(Measurement) == 56);

inline double Distance(const Position &a, const Position &b) {
    return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

// The network can fit a rigid hand even to a blank scene. Require repeated agreement with
// XRService before a dropout. Track relative motion from that anchor, so the model's static
// position bias doesn't jump the hand on entry. Never integrate velocity between images.
class Fallback {
public:
    void Reset() {
        last_ = 0;
        matches_ = 0;
        updated_ = false;
        count_ = 0;
    }

    // An inference may take several camera periods. Compare it with the position
    // at exposure, not the position at delivery (especially during a swing).
    void Optical(double time, const double position[3]) {
        if (count_ && time <= history_[(count_ - 1) % history_.size()].time) return;
        history_[count_++ % history_.size()] = {time, {position[0], position[1], position[2]}};
    }

    void Observe(const Measurement &m, double now, bool optical, const Position &held) {
        if (!(now >= m.time && now - m.time < .15 && m.time > last_)) return;
        const double gap = m.time - last_;
        last_ = m.time;
        if (gap > .25) matches_ = 0;
        // The quantized deviation head saturates at sigmoid(-3), about 48 mm.
        // Treat a prediction near that ceiling as no position evidence.
        if (!(m.rms >= 0 && m.rms < .015 && m.sigma > 0 && m.sigma < .04 &&
              m.rotation_error >= 0 && m.rotation_error < .65 && Distance(m.position, held) < 1.0)) {
            matches_ = 0;
            return;
        }
        const Sample *nearest = nullptr;
        for (size_t n = 0; n < std::min(count_, history_.size()); ++n) {
            const auto &sample = history_[n];
            if (!nearest || std::abs(sample.time - m.time) < std::abs(nearest->time - m.time)) nearest = &sample;
        }
        if (nearest && std::abs(nearest->time - m.time) < .012) {
            if (Distance(m.position, nearest->position) > .12) {
                matches_ = 0;
                return;
            }
            for (int i = 0; i < 3; ++i) offset_[i] = nearest->position[i] - m.position[i];
            matches_ = std::min(3, matches_ + 1);
            return;
        }
        if (optical) {
            matches_ = 0;
            return;
        }
        if (matches_ < 3) return;
        Position proposed{};
        for (int i = 0; i < 3; ++i) proposed[i] = m.position[i] + offset_[i];
        if (Distance(proposed, held) > .045 + 6.5 * gap) return;
        for (int i = 0; i < 3; ++i) position_[i] = held[i] + .65 * (proposed[i] - held[i]);
        updated_ = true;
    }

    bool Take(double held[3]) {
        if (!updated_) return false;
        std::copy(position_.begin(), position_.end(), held);
        updated_ = false;
        return true;
    }

private:
    struct Sample { double time; Position position; };
    std::array<Sample, 96> history_{};
    size_t count_ = 0;
    double last_ = 0;
    int matches_ = 0;
    bool updated_ = false;
    Position offset_{}, position_{};
};

}  // namespace evpr
