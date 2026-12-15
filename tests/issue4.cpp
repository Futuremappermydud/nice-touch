#include "../app/cadence.h"
#include "../steamvr/src/shared_state.h"

#include <cassert>
#include <cmath>

using namespace nt;

namespace {
std::vector<double> frames(double start, double period, int count) {
    std::vector<double> result;
    for (int i = 0; i < count; ++i) result.push_back(start + i * period);
    return result;
}
bool near(double a, double b) { return std::abs(a - b) < 1e-9; }

void cadence() {
    assert(near(*camera_cadence(frames(100, 1 / 30.0, 30)), 1 / 30.0));
    assert(near(*camera_cadence(frames(100, .03, 30)), .03));
    // The raw clock runs a few tens of ppm off the cameras' (issue #4 measured 29,999.3 µs).
    assert(near(*camera_cadence(frames(100, .0299993, 30)), .03));
    assert(std::abs(*camera_cadence(frames(100, .025, 30)) - .025) < 1e-6);
    assert(!camera_cadence({}));
    assert(!camera_cadence(frames(100, .03, 5)));
    // Dropped reports leave multiples of the period.
    auto gaps = frames(100, .03, 30);
    gaps.erase(gaps.begin() + 20);
    gaps.erase(gaps.begin() + 7);
    assert(near(*camera_cadence(gaps), .03));
    // The newest frames decide after a change, and an even mix decides nothing.
    auto change = frames(100, 1 / 30.0, 10);
    for (auto time : frames(change.back() + .03, .03, 20)) change.push_back(time);
    assert(near(*camera_cadence(change), .03));
    change.resize(16);
    assert(!camera_cadence(change));
    assert(!camera_cadence(std::vector<double>(30, 100.0)));
    assert(led_period(1 / 30.0) == 33333 && led_period(.03) == 30000);
}
void link_without_imu() {
    nice_touch::SharedState state{};
    state.flags = nice_touch::kConnected | nice_touch::kOrientationValid;
    state.heartbeat = 100;
    state.sample_time = 99.99;
    assert(nice_touch::LinkLive(state, 100.01) && nice_touch::ImuLive(state, 100.01));
    assert(nice_touch::InputTime(state, 100.01) == 99.99);
    state.sample_time = 40;  // no IMU for a minute: inputs still count, the orientation doesn't
    assert(nice_touch::LinkLive(state, 100.01) && !nice_touch::ImuLive(state, 100.01));
    assert(nice_touch::InputTime(state, 100.01) == 100);
    assert(!nice_touch::LinkLive(state, 101));  // the service stopped publishing
    state.flags = 0;
    assert(!nice_touch::LinkLive(state, 100.01));
}
}

int main() {
    cadence();
    link_without_imu();
}
