#pragma once
#include "common.h"

#include <deque>
#include <set>

namespace nt {
inline bool pair_name(const std::string& name) { return name == "frame" || name == "quest"; }
inline bool mode_name(const std::string& name) { return name == "auto" || pair_name(name); }
struct FrameController {
    std::string role;
    bool connected = false, charging = false, armed = false;
    std::optional<double> battery;
    std::optional<int> index;
    uint32_t adverts = 0;
    double last_advert = -1e9;
    std::vector<double> recent;
};
struct Decision { bool quest, handover, probe, scan; };

class Modes {
    double frame_last_seen, hold_until = -1e9;
    bool connected() const;
    void note(double now, std::string message);
    void switch_to(std::string pair, double now, std::string message);
    void begin_handover(double now, std::string message);
public:
    std::string mode, owner, reason = "starting";
    double since;
    bool frame_report_ok = false, quest_paired = true;
    std::optional<double> handover_since;
    std::map<std::string, FrameController> frames;
    std::deque<std::pair<double, std::string>> events;
    Modes(std::string mode, double now);
    void set_mode(const std::string& value, double now);
    void request(const std::string& pair, double now);
    void report(const std::optional<Json>& controllers, double now);
    void adverts(const std::vector<std::pair<std::string, uint32_t>>& counts, double now);
    void touch_woke(const std::string& side, double now);
    void quest_started(double now);
    // Keeps automatic switching from acting on the Frame controllers' state until the given time.
    void hold(double until) { hold_until = until; }
    Decision decide(double now);
};

constexpr int resting_period = 12000, settling_period = 50000;
// The Frame pair must rest this long before the probe runs at resting_period.
constexpr double settle_seconds = 3;
using Motion = std::optional<std::pair<double, double>>;
// motion: largest speed and spin over the last second; none when unknown or untracked.
bool resting(const std::pair<double, double>& motion);
// The probe costs the Frame links packets, so it runs only while the Frame pair is tracked and set down
// and the headset is moving: someone wearing it has put the Frame controllers down (issue #6).
std::optional<int> probe_period(const Motion& frame, const Motion& head, double rested);

class TouchWake {
    struct Track {
        double last, calm_since;
        int calm_windows;
        bool armed;
        std::deque<double> fast, gaps;
    };
    std::map<uint64_t, Track> tracks;
    std::set<uint64_t> recent;
    double silence(uint64_t id) const { return recent.count(id) ? 60 : 10; }
public:
    double clock = 0;
    explicit TouchWake(std::set<uint64_t> recent) : recent(std::move(recent)) {}
    bool heard(uint64_t id, bool quick);
    bool armed(uint64_t id) const;
    std::string describe(uint64_t id) const;
};
}
