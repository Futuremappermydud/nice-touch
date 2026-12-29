#include "stream.h"
#include "firmware.h"

#include <sys/mman.h>
#include <zlib.h>

namespace nt {
using namespace nice_touch;
void LedSettings::validate() const {
    require(period == 0 || (period >= 1000 && period <= 500000), "LED period must be 0 (auto) or 1000–500000 µs");
    require(ontime >= 0 && ontime <= 75, "LED on-time must be 0–75 µs");
}
Publisher::Publisher(const fs::path& path, uint32_t hand, bool shared)
    : hand(hand), shared(shared ? uint32_t(kRoyShared) : 0) {
    Fd fd(open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644));
    check(fd.get(), "open " + path.string());
    check(ftruncate(fd.get(), sizeof(block)), "size shared state");
    auto* map = mmap(nullptr, sizeof(block), PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
    require(map != MAP_FAILED, "map shared state");
    mapping = static_cast<SharedState*>(map);
    disconnect();
}
Publisher::~Publisher() {
    disconnect();
    munmap(mapping, sizeof(block));
}
void Publisher::commit() {
    block.magic = kStateMagic;
    block.hand = hand;
    block.heartbeat = now();
    block.checksum = 0;
    block.checksum = crc32(0, reinterpret_cast<const Bytef*>(&block), sizeof(block));
    std::memcpy(mapping, &block, sizeof(block));
}
void Publisher::disconnect() {
    // Keep the ring's sequence across radio sessions, but expose a blank block
    // while disconnected. The driver can retain its ring cursor across a retry.
    SharedState disconnected{};
    disconnected.magic = kStateMagic;
    disconnected.seq = ++block.seq;
    disconnected.flags = shared;
    disconnected.hand = hand;
    disconnected.heartbeat = now();
    disconnected.checksum = crc32(0, reinterpret_cast<const Bytef*>(&disconnected), sizeof(disconnected));
    std::memcpy(mapping, &disconnected, sizeof(disconnected));
}
void Publisher::publish(const Host& host, const Frame& frame, bool connected, double sample_time,
                        const std::vector<ImuRecord>& samples) {
    for (const auto& sample : samples) block.imu[block.imu_written++ % kImuRing] = sample;
    ++block.seq;
    block.flags = shared;
    if (connected) {
        block.flags |= kConnected;
        if (frame.valid) block.flags |= kOrientationValid;
    }
    block.sample_time = sample_time;
    block.buttons = host.input.buttons;
    block.touches = host.input.touches;
    block.proximity = connected ? host.input.proximity : 0;
    block.battery = host.input.battery.value_or(255);
    block.trigger = host.input.trigger;
    block.grip = host.input.grip;
    block.stick_x = host.input.stick_x;
    block.stick_y = host.input.stick_y;
    block.serial = host.bond.id;
    block.imu_timestamp = frame.timestamp;
    std::copy(frame.orientation.begin(), frame.orientation.end(), block.orientation);
    std::copy(frame.rate.begin(), frame.rate.end(), block.angular_velocity);
    std::copy(frame.gyro.begin(), frame.gyro.end(), block.gyro);
    std::transform(frame.accel.begin(), frame.accel.end(), block.accel, [](float value) { return value * gravity; });
    commit();
}
double ClockMap::convert(uint32_t timestamp, double received) {
    if (last) {
        const uint32_t delta = timestamp - *last;
        if (delta > 1000000) offset.reset();
        else unwrapped += delta;
    }
    last = timestamp;
    const double seconds = unwrapped * 1e-6;
    const double candidate = received - seconds;
    if (!offset || candidate < *offset || seconds - best_age > 5) {
        offset = candidate;
        best_age = seconds;
    }
    return seconds + *offset;
}
double ClockMap::peek(uint32_t timestamp) const { return (unwrapped + static_cast<int32_t>(timestamp - *last)) * 1e-6 + *offset; }

ControllerStream::ControllerStream(Host& host, Publisher& publisher, LedSettings leds, std::string side)
    : publisher(publisher), leds(leds), host(host), side(std::move(side)) {
    log(this->side + ": Roy is hosting controller " + host.bond.serial);
}
void ControllerStream::update(const Frame& frame, int period, int delay) {
    const auto& stats = host.stats;
    const bool live = stats.uplinks > 0 && stats.beacons - stats.last_uplink < 100;
    const bool changed = live != connected;
    if (changed) {
        connected = live;
        log(side + (live ? ": controller connected" : ": controller disconnected"));
        haptics_enabled = false;
        pending.reset();
        amplitude = 0;
        play_until = buffered_until = 0;
    }
    update_led(period, delay, changed);
    update_firmware(frame.received, changed);
    check_imu(frame.received, changed);
    if (frame.received - mark_time >= 2) {
        const auto beacons = stats.beacons - mark_beacons;
        if (beacons && mark_beacons) quality = std::clamp(double(stats.uplinks - mark_uplinks) / beacons, 0.0, 1.0);
        mark_time = frame.received;
        mark_beacons = stats.beacons;
        mark_uplinks = stats.uplinks;
    }
    std::vector<ImuRecord> samples;
    for (const auto& raw : frame.samples) {
        const auto timestamp = read<uint32_t>(raw.bytes);
        if (last_imu == timestamp) continue;
        last_imu = timestamp;
        ImuRecord record{};
        record.time = clock.convert(timestamp, raw.received);
        record.timestamp = timestamp;
        constexpr double accel = gravity / 1000;
        // 8.192 counts per deg/s for both the Touch Plus and the MX Ink (measured against gravity).
        constexpr double gyro = 3.14159265358979323846 / (180 * 8.192);
        constexpr size_t axes[] = {0, 2, 1};
        for (size_t i = 0; i < 3; ++i) {
            const int sign = i == 1 ? -1 : 1;
            record.accel[i] = sign * read<int16_t>(raw.bytes, 6 + axes[i] * 2) * accel;
            record.gyro[i] = sign * read<int16_t>(raw.bytes, 12 + axes[i] * 2) * gyro;
        }
        if (!held) {
            held = record;
            continue;
        }
        const uint32_t gap = timestamp - held->timestamp;
        if (gap <= 3000) {
            held->time = (held->time + record.time) / 2;
            held->timestamp += gap / 2;
            for (size_t i = 0; i < 3; ++i) {
                held->accel[i] = (held->accel[i] + record.accel[i]) / 2;
                held->gyro[i] = (held->gyro[i] + record.gyro[i]) / 2;
            }
            samples.push_back(*held);
            held.reset();
        } else {
            samples.push_back(*held);
            held = record;
        }
    }
    const auto sample_time = samples.empty() ? clock.convert(frame.timestamp, frame.received) : clock.peek(frame.timestamp);
    if (host.stylus) {
        // The stylus input (notification id 20) isn't in the controller frame.input; read it from
        // Roy's generic notification store and decode it into host.input before publishing.
        const auto [n, report] = host.notification(20);
        if (n && report.size() >= 5) host.input.update_stylus(report);
    }
    publisher.publish(host, frame, connected, sample_time, samples);
}
// Reads the controller's firmware version once per connection. It's only for diagnosis, so
// after a few unanswered requests the controller carries on without one.
void ControllerStream::update_firmware(double time, bool changed) {
    constexpr int tries = 5;
    if (changed) {
        if (firmware_tries) host.stop_replies();
        firmware.reset();
        firmware_tries = 0;
        next_firmware = time + 1; // the LED config goes first
    }
    if (!connected || !ready_sent || firmware || firmware_tries > tries || time < next_firmware) return;
    if (firmware_tries) {
        for (const auto& reply : host.replies()) {
            firmware = firmware_version(reply);
            if (!firmware) continue;
            host.stop_replies();
            log(side + ": controller firmware " + *firmware);
            return;
        }
    }
    if (firmware_tries == tries) {
        ++firmware_tries;
        host.stop_replies();
        log(side + ": controller didn't report its firmware version");
        return;
    }
    if (host.downlink_busy()) {
        next_firmware = time + .05;
        return;
    }
    host.read_register(firmware_register);
    ++firmware_tries;
    next_firmware = time + .5;
}
// A connected controller normally sends an IMU sample every 2 ms. When none arrive, log what does.
void ControllerStream::check_imu(double time, bool changed) {
    if (changed || host.stats.imu != imu_seen) {
        imu_seen = host.stats.imu;
        imu_mark = time;
        next_imu_report = time + 5;
        return;
    }
    if (!connected || time < next_imu_report) return;
    next_imu_report = time + 60;
    log(side + ": no IMU samples from firmware " + firmware.value_or("unknown") + " for " + std::to_string(int(time - imu_mark)) + " s. Messages (id:bytes x count = latest): "
        + host.message_summary());
    const auto text = host.controller_log();
    if (!text.empty()) log(side + ": controller log:\n" + text);
}
void ControllerStream::update_led(int period, int delay, bool changed) {
    const double time = now();
    if (period != leds.period || delay != leds.delay || changed) {
        if (changed) ready_sent = active_sent = false;
        applied = confirmed = false;
        next_led = retry_led = 0;
        leds.period = period;
        leds.delay = delay;
        if (connected) baseline = host.notification(11).first;
    }
    if (!connected || time < next_led) return;
    next_led = time + (confirmed ? 1 : .2);
    if (!ready_sent) {
        if (!host.downlink_busy()) {
            if (host.stylus && !active_sent) {
                // The service puts the stylus in standby (0x06 = 1) when it hands Roy to the Frame
                // controllers, and standby outlives the link: the stylus rejoins with its IR LEDs off.
                host.send_register(0x06, {0});
                active_sent = true;
                return;
            }
            host.send_register(9, {0});
            ready_sent = true;
        }
        return;
    }
    Bytes wanted;
    append(wanted, uint32_t(leds.period));
    append(wanted, uint32_t(leds.ontime));
    append(wanted, int32_t(leds.delay));
    const auto [count, reported] = host.notification(11);
    if (count > baseline && reported.size() >= wanted.size() && std::equal(wanted.begin(), wanted.end(), reported.begin())) {
        if (!applied) log(side + ": LED config applied");
        applied = confirmed = true;
        return;
    }
    applied = false;
    if (time >= retry_led && !host.downlink_busy()) {
        host.send_register(0x28, wanted);
        retry_led = time + (retry_led == 0 ? .6 : 4);
    }
}
void ControllerStream::vibrate(double issued, double duration, double level) {
    const uint8_t strength = std::nearbyint(255 * std::clamp(level, 0.0, 1.0));
    if (duration < 0 || !strength) {
        pending.reset();
        play_until = 0;
    } else {
        pending = Effect{issued, duration == 0 ? .024 : duration, strength};
    }
}
bool ControllerStream::haptics(double time) {
    if (!connected || !ready_sent) return false;
    if (pending && time - pending->issued > .1) pending.reset();
    if (!pending && buffered_until >= play_until) return false;
    if (time < buffered_until - .008 || host.downlink_busy()) return false;
    if (!haptics_enabled) {
        host.send_register(0xa1, {0}, 8);
        haptics_enabled = true;
        return true;
    }
    const double start = std::max(time, buffered_until);
    if (pending) {
        play_until = start + pending->duration;
        amplitude = pending->level;
        pending.reset();
    } else if (start >= play_until) {
        play_until = buffered_until;
        return false;
    }
    const double remaining = std::max(1.0, std::nearbyint((play_until - start) / .002));
    const auto count = static_cast<uint8_t>(std::min(20.0, remaining));
    Bytes payload(32);
    payload[0] = count;
    std::fill_n(payload.begin() + 1, count, amplitude);
    host.send_register(0x9b, payload, 8);
    buffered_until = start + count * .002;
    if (count == remaining) play_until = buffered_until;
    return true;
}
}
