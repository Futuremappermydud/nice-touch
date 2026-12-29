#pragma once
#include "common.h"
#include "process.h"

#include <map>

namespace nt {
constexpr uint32_t mailbox = 0x20010000;
constexpr uint32_t ble_scan = mailbox + 0x4acc;
using Address = std::array<uint8_t, 6>;

class RadioLock {
    Fd fd;
public:
    RadioLock();
};
class RoyLink {
    Fd connection;
    Fd logfile;
    Process openocd;
public:
    RoyLink();
    std::string command(const std::string& tcl);
    std::vector<uint32_t> words(uint32_t address, unsigned count, unsigned width = 32);
    uint32_t word(uint32_t address) { return words(address, 1).front(); }
    Bytes bytes(uint32_t address, unsigned count);
    void write_words(uint32_t address, const std::vector<uint32_t>& values, unsigned width = 32);
    void write_bytes(uint32_t address, const Bytes& values);
    void reset() noexcept;
};
struct Bond {
    uint32_t host;
    uint64_t id;
    std::string serial;
    Bytes network, device;
};
Bond load_bond(const fs::path& path);
Bytes random_bytes(int count);
std::optional<Bytes> decrypt(const Bytes& key, uint8_t header, const Bytes& data, uint64_t timestamp, uint16_t nonce);
Bytes encrypt(const Bytes& key, uint8_t aad, const Bytes& plaintext, const Bytes& nonce);

struct Input {
    uint32_t buttons = 0, touches = 0, proximity = 0;
    std::optional<int> battery;
    float trigger = 0, grip = 0, stick_x = 0, stick_y = 0;
    void update(uint8_t id, const Bytes& frame, size_t at);
    void update_stylus(const Bytes& report);  // MX Ink notification id 20
};
struct RawImu {
    double received;
    Bytes bytes;
};
struct Frame {
    double received;
    uint32_t timestamp;
    bool valid;
    std::array<float, 4> orientation;
    std::array<float, 3> rate, accel, gyro;
    std::vector<RawImu> samples;
};
struct RadioStats {
    uint32_t beacons = 0, uplinks = 0, last_uplink = 0, mic_failed = 0, crc_failed = 0, dropped = 0, imu = 0;
};
class Host {
    Fd spi;
    uint32_t token = 0, offset = 0, keepalive = 0, rx_index = 0, imu_index = 0, frame_index = 0, reply_index = 0;
    int spi_failures = 0, timestamp_shift = 0;
    uint16_t nonce;
    double next_keepalive = 0;
    double next_accept = 0;
    Bytes spi_read();
    void accept(uint32_t slot);
public:
    RoyLink& link;
    Bond bond;
    Input input;
    bool stylus = false;   // MX Ink: decode notification id 20 for input
    // Controllers on this Pulsar network that asked to connect, including ones this session doesn't
    // host (e.g. the stylus while the right Touch Plus holds the slot): id -> last time heard.
    std::map<uint64_t, double> heard;
    std::map<uint64_t, int> knocks;  // distinct knocks (≥ 1 s apart) per id this session
    RadioStats stats;
    std::unique_ptr<Host> second;
    explicit Host(RoyLink& link, Bond bond, const std::optional<Bond>& secondary = {});
    void start(bool use_spi, const std::vector<Address>& targets);
    std::optional<Frame> poll(bool accept_connections);
    void send_register(uint8_t reg, const Bytes& data, uint32_t repeat = 16, bool read = false);
    // Asks for a register. The answer arrives in replies(), which holds only that register's
    // frames until stop_replies().
    void read_register(uint8_t reg);
    std::vector<Bytes> replies();
    void stop_replies();
    bool downlink_busy();
    std::pair<uint32_t, Bytes> notification(uint8_t id);
    std::string message_summary();
    std::string controller_log();
    void adjust(int microseconds);
    std::string summary() const;
};
}
