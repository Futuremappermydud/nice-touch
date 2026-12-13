#include "modes.h"

namespace nt {
namespace {
std::string name(const std::string& serial, const FrameController& frame) {
    return frame.role.empty() ? serial : frame.role;
}
}
Modes::Modes(std::string selected, double now)
    : frame_last_seen(now), mode(std::move(selected)), owner(mode == "quest" ? "quest" : "frame"), since(now) {
    require(mode_name(mode), "unknown mode");
}
bool Modes::connected() const {
    return std::any_of(frames.begin(), frames.end(), [](const auto& entry) { return entry.second.connected; });
}
void Modes::note(double now, std::string message) {
    events.emplace_back(now, std::move(message));
    if (events.size() > 20) events.pop_front();
}
void Modes::switch_to(std::string pair, double now, std::string message) {
    owner = std::move(pair);
    since = now;
    reason = std::move(message);
    handover_since.reset();
    if (owner == "frame") frame_last_seen = now;
    note(now, reason);
}
void Modes::begin_handover(double now, std::string message) {
    handover_since = now;
    reason = std::move(message);
}
void Modes::set_mode(const std::string& value, double now) {
    require(mode_name(value), "unknown mode");
    if (value == mode) return;
    mode = value;
    note(now, "mode set to " + value);
    if (mode == "frame" && owner != "frame") switch_to("frame", now, "Frame controllers selected");
    else if (mode == "quest" && owner != "quest") begin_handover(now, "switching to Quest controllers");
    else if (mode == "auto") handover_since.reset();
}
void Modes::request(const std::string& pair, double now) {
    if (pair == "frame" && owner != "frame") {
        switch_to("frame", now, "switched to Frame controllers from the menu");
    } else if (pair == "frame" && mode == "auto" && handover_since) {
        handover_since.reset();
        reason = "cancelled switch to Quest controllers";
        note(now, reason);
    } else if (pair == "quest" && owner != "quest" && !handover_since) {
        begin_handover(now, "switching to Quest controllers");
        note(now, "switch to Quest controllers requested");
    }
}
void Modes::report(const std::optional<Json>& controllers, double now) {
    frame_report_ok = controllers.has_value();
    if (!controllers) return;
    std::set<std::string> reported;
    for (const auto& entry : *controllers) {
        const auto serial = entry.at("serial").get<std::string>();
        reported.insert(serial);
        auto& frame = frames[serial];
        const auto role = optional<std::string>(entry, "role").value_or("");
        if (!role.empty()) frame.role = role;
        if (entry.contains("battery")) frame.battery = optional<double>(entry, "battery");
        if (entry.contains("index")) frame.index = optional<int>(entry, "index");
        frame.charging = truth(entry, "charging");
        const bool is_connected = truth(entry, "connected");
        if (frame.connected != is_connected)
            note(now, "Frame controller " + name(serial, frame) + (is_connected ? " connected" : " disconnected"));
        frame.connected = is_connected;
    }
    for (auto& [serial, frame] : frames) {
        if (frame.connected && !reported.count(serial)) {
            frame.connected = false;
            note(now, "Frame controller " + name(serial, frame) + " disconnected");
        }
    }
    if (owner == "frame" && connected()) frame_last_seen = now;
}
void Modes::adverts(const std::vector<std::pair<std::string, uint32_t>>& counts, double now) {
    if (owner != "quest") return;
    for (const auto& [serial, count] : counts) {
        auto it = frames.find(serial);
        if (it == frames.end()) continue;
        auto& frame = it->second;
        const unsigned added = count >= frame.adverts ? count - frame.adverts : count;
        frame.adverts = count;
        auto& recent = frame.recent;
        recent.erase(std::remove_if(recent.begin(), recent.end(), [&](double t) { return now - t > 2; }), recent.end());
        if (added) {
            frame.last_advert = now;
            recent.insert(recent.end(), std::min(added, 2u), now);
        } else if (!frame.armed && now - frame.last_advert >= 4) {
            frame.armed = true;
        }
        if (frame.armed && recent.size() >= 2 && mode == "auto") {
            switch_to("frame", now, "Frame controller " + name(serial, frame) + " woke up");
            return;
        }
    }
}
void Modes::touch_woke(const std::string& side, double now) {
    if (mode != "auto" || owner != "frame" || handover_since) return;
    const auto message = "Quest controller " + side + " woke up";
    note(now, message);
    begin_handover(now, message);
}
void Modes::quest_started(double now) {
    for (auto& entry : frames) {
        auto& frame = entry.second;
        frame.adverts = 0;
        frame.recent.clear();
        frame.armed = frame.connected = false;
        frame.last_advert = now;
    }
}
Decision Modes::decide(double now) {
    const bool live = connected();
    if (!quest_paired) {
        handover_since.reset();
        if (owner != "frame") switch_to("frame", now, "no Touch Plus paired");
        return {false, false, false, false};
    }
    if (mode == "frame") {
        if (owner != "frame") switch_to("frame", now, "Frame controllers selected");
    } else if (owner == "frame" && handover_since) {
        if (!live || now - *handover_since >= 20 || !frame_report_ok)
            switch_to("quest", now, live ? "switched to Quest controllers; Frame controllers still awake"
                                         : "switched to Quest controllers");
    } else if (mode == "quest") {
        if (owner != "quest") switch_to("quest", now, "Quest controllers selected");
    } else if (owner == "frame" && frame_report_ok && now >= hold_until && now - since >= 15 && now - frame_last_seen >= 3 && !live) {
        switch_to("quest", now, "no Frame controller awake");
    }
    const bool handover = owner == "frame" && handover_since.has_value();
    return {owner == "quest", handover,
            mode == "auto" && owner == "frame" && !handover && frame_report_ok && live,
            mode == "auto" && owner == "quest" && !frames.empty()};
}
bool resting(const std::pair<double, double>& motion) { return motion.first < .015 && motion.second < .06; }
std::optional<int> probe_period(const Motion& frame, const Motion& head, double rested) {
    if (!frame || !head || !resting(*frame) || resting(*head)) return {};
    return rested >= settle_seconds ? resting_period : settling_period;
}
bool TouchWake::armed(uint64_t id) const {
    const auto it = tracks.find(id);
    return it == tracks.end() ? clock >= silence(id) : it->second.armed || clock - it->second.last >= silence(id);
}
bool TouchWake::heard(uint64_t id, bool quick) {
    auto [it, inserted] = tracks.try_emplace(id, Track{clock, clock, 1, clock >= silence(id), {}, {}});
    if (inserted) return false;
    auto& track = it->second;
    const double gap = clock - track.last;
    track.last = clock;
    if (gap < .7) return false;
    track.gaps.push_back(gap);
    if (track.gaps.size() > 8) track.gaps.pop_front();
    if (gap >= silence(id)) track.armed = true;
    if (gap > 2) {
        ++track.calm_windows;
        if (clock - track.calm_since >= 30 && track.calm_windows >= 3) track.armed = true;
        if (gap >= 3) track.fast.clear();
        return false;
    }
    while (!track.fast.empty() && clock - track.fast.front() > 5) track.fast.pop_front();
    track.fast.push_back(clock);
    if (quick && gap >= .8 && gap <= 1.6) return true;
    if ((track.armed || quick) && track.fast.size() >= 2) return true;
    if (!track.armed) {
        track.calm_since = clock;
        track.calm_windows = 0;
    }
    return false;
}
std::string TouchWake::describe(uint64_t id) const {
    const auto it = tracks.find(id);
    if (it == tracks.end()) return "not heard";
    std::ostringstream out;
    out << "window gaps " << std::fixed << std::setprecision(1);
    const char* sep = "";
    for (auto gap : it->second.gaps) {
        out << sep << gap;
        sep = ", ";
    }
    out << " s" << (recent.count(id) ? " (was connected)" : "");
    return out.str();
}
}
