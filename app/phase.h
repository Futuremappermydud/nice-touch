#pragma once
#include "radio.h"
#include "../steamvr/src/exposure_tap.h"

#include <deque>

namespace nt {
class PhaseLock {
    Host& host;
    const bool enabled;
    int base_delay, adjustment = 0;
    std::optional<double> cadence;
    Fd gpio;
    const nice_touch::ExposureRing* exposure = nullptr;
    std::deque<std::array<double, 3>> samples;
    std::optional<std::array<double, 3>> fit;
    struct Strobe { uint32_t sequence; double before, after; };
    std::optional<Strobe> pending;
    double residual = 0, next_strobe = 0, next_update = 0, next_check = 0, next_report = 0;
    double deadline;
    unsigned lost = 0;
    bool locked = false, released = false;
    void measure();
    bool line_ready();
    void line_set(bool on);
    void sync(double time);
    void refit();
    std::optional<nice_touch::ExposureEntry> latest();
public:
    int period, delay;
    PhaseLock(Host& host, int period, int delay);
    ~PhaseLock();
    void step();
    bool ready();
};
}
