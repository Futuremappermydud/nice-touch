#include "../app/cadence.h"
#include "../app/firmware.h"
#include "../roy/imu_format.h"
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
void firmware() {
    // The versions in the two Elk images we have (docs/pulsar-host.md).
    Bytes reply{0x24, 0x41, 207, 5, 0, 0};
    reply.resize(30);
    assert(firmware_version(reply) == "207.5.0");
    assert(firmware_version({0x24, 0x41, 210, 37, 0xff, 0xff}) == "210.37.65535");
    assert(!firmware_version({0x28, 0x41, 210, 37, 0xff, 0xff})); // another register
    assert(!firmware_version({0x24, 0x41, 210, 37, 0xff}));       // cut short
    assert(!firmware_version({0x24, 0x41, 0, 0, 0, 0}));
    assert(!firmware_version({}));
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
void short_imu() {
    // Samples every 1980 µs cross the 16-bit wrap.
    uint32_t truth = 60000, last = truth;
    for (int i = 0; i < 200; ++i) {
        truth += 1980;
        last = imu_unwrap(uint16_t(truth), last, 1);
        assert(last == truth);
    }
    // After a dropout of several wraps, the oldest queued sample can lag the beacons.
    for (uint32_t gap : {50000u, 70000u, 400000u, 5000000u})
        for (uint32_t lag : {0u, 4000u, 14000u})
            assert(imu_unwrap(uint16_t(truth + gap - lag), truth, gap / 2000) == truth + gap - lag);
    assert(imu_unwrap(uint16_t(0xffffff00u + 1980), 0xffffff00u, 1) == uint32_t(0xffffff00u + 1980));
    // Same sample as the 18-byte message, with the timestamp's upper half restored.
    const uint8_t in[IMU_SHORT_SAMPLE] = {0x10, 0x00, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    uint8_t out[IMU_SAMPLE];
    imu_expand(in, 1, 0x0001fff0, 1, out);
    const uint8_t wanted[IMU_SAMPLE] = {0x10, 0x00, 0x02, 0x00, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    assert(std::equal(out, out + IMU_SAMPLE, wanted));
    imu_expand(in, 0, 12345, 9, out);
    assert(out[0] == 0x10 && out[1] == 0 && out[2] == 0 && out[3] == 0);
}
}

int main() {
    firmware();
    short_imu();
    cadence();
    link_without_imu();
}
