#pragma once
#include "modes.h"
#include "radio.h"

#include <condition_variable>
#include <mutex>

namespace nt {
struct KnownControllers {
    std::map<std::string, std::string> roles;
    KnownControllers();
    bool learn(const std::string& serial, const std::string& role = "");
    std::vector<std::string> targets() const;
};
std::optional<Json> frame_report(double time);
Address air_address(const std::string& serial);

class MotionMonitor {
    Process helper;
    std::optional<Pipe> pipe;
    std::string buffer;
    std::map<int, std::deque<std::array<double, 3>>> samples;
    double last_sample = -1e9, retry = 0;
public:
    void poll(double now);
    std::optional<std::pair<double, double>> motion(const std::vector<int>& indices, double now) const;
};

class SteamVrPower {
    std::mutex mutex;
    std::condition_variable wake;
    bool handover = false, stopping = false, changed = false;
    unsigned generation = 0;
    std::vector<int> pending;
    std::optional<double> saved;
    std::thread worker;
    void run();
    void reconcile(bool accelerated);
public:
    SteamVrPower();
    ~SteamVrPower();
    void begin(std::vector<int> indices = {});
    void fallback();
    void end();
};
}
