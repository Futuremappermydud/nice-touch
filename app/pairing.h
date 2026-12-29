#pragma once
#include "radio.h"

namespace nt {
// A controller in pairing mode advertises its 64-bit ID and a type word on Roy's discovery channel.
// On a Touch Plus, bit 16 of the type is set on the right controller (left ab41… 0x10001601,
// right e135… 0x10011601). The MX Ink's type hasn't been recorded yet.
struct Advert {
    uint64_t id;
    uint32_t type;
    std::string side() const { return type >> 16 & 1 ? "right" : "left"; }
    bool touch_plus() const { return (type & ~0x10000u) == 0x10001601; }
};

// Owns Roy for one pairing attempt and resets it to its stock firmware afterwards.
class Pairing {
    RadioLock lock;
    RoyLink link;
    uint32_t sequence = 0, seen = 0;
    std::function<bool()> cancelled;
    Bytes exchange(uint8_t reg, const Bytes& data, bool read_register);
public:
    explicit Pairing(std::function<bool()> cancelled = [] { return false; });
    ~Pairing() { link.reset(); }
    // Loads the listener with no target: it records every advertisement it hears.
    void discover();
    // Advertisements heard since the last call, oldest first.
    std::vector<Advert> adverts();
    // Loads the listener for one controller and waits for its first device-management reply.
    void connect(uint64_t controller, double seconds);
    // Exchanges keys and writes the bond. The staged file holds the keys while the controller confirms.
    // Pass another bond to put this controller on the same host and network.
    void bond(uint64_t controller, const fs::path& path, const std::optional<Bond>& share);
};
}
