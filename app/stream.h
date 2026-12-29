#pragma once
#include "radio.h"
#include "../steamvr/src/shared_state.h"

namespace nt {
constexpr double gravity = 9.80665;
struct LedSettings {
    int period = 0, ontime = 75, delay = -9;
    void validate() const;
};
class Publisher {
    nice_touch::SharedState* mapping;
    nice_touch::SharedState block{};
    uint32_t hand, shared;
    void commit();
public:
    Publisher(const fs::path& path, uint32_t hand, bool shared);
    Publisher(const Publisher&) = delete;
    Publisher& operator=(const Publisher&) = delete;
    ~Publisher();
    void publish(const Host& host, const Frame& frame, bool connected, double sample_time,
                 const std::vector<nice_touch::ImuRecord>& samples);
    void disconnect();
};
class ClockMap {
    std::optional<uint32_t> last;
    int64_t unwrapped = 0;
    std::optional<double> offset;
    double best_age = 0;
public:
    double convert(uint32_t timestamp, double received);
    double peek(uint32_t timestamp) const;
};
class ControllerStream {
    Publisher& publisher;
    ClockMap clock;
    std::optional<uint32_t> last_imu;
    std::optional<nice_touch::ImuRecord> held;
    double mark_time = now();
    uint32_t mark_beacons = 0, mark_uplinks = 0;
    LedSettings leds;
    bool ready_sent = false, applied = false, confirmed = false;
    bool active_sent = false;  // stylus: standby (register 0x06) cleared on this connection
    uint32_t baseline = 0;
    double next_led = 0, retry_led = 0;
    void update_led(int period, int delay, bool changed);
    uint32_t imu_seen = 0;
    double imu_mark = 0, next_imu_report = 0;
    void check_imu(double time, bool changed);
    int firmware_tries = 0;
    double next_firmware = 0;
    void update_firmware(double time, bool changed);
    bool haptics_enabled = false;
    struct Effect { double issued, duration; uint8_t level; };
    std::optional<Effect> pending;
    uint8_t amplitude = 0;
    double play_until = 0;
public:
    Host& host;
    std::string side;
    bool connected = false;
    std::optional<double> quality;
    std::optional<std::string> firmware;
    double buffered_until = 0;
    ControllerStream(Host& host, Publisher& publisher, LedSettings leds, std::string side);
    void update(const Frame& frame, int period, int delay);
    void vibrate(double issued, double duration, double level);
    bool haptics(double time);
};
}
