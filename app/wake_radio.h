#pragma once
#include "radio.h"
#include "stock_image.h"

namespace nt {

struct WakePoll {
    uint32_t cycles;
    bool packet = false;
    std::optional<uint64_t> controller;
};

// Listen for Touch Plus connection requests between the stock radio's BLE events.
class WakeRadio {
    RadioLock lock;
    RoyLink link;
    const Bond& bond;
    uint16_t nonce;
    uint32_t state = 0, keepalive = 0, heard = 0;
    bool started = false;
    std::optional<int> period;
    void start(std::optional<int> cadence);
    void stop();
    void set_period(std::optional<int> cadence);
    std::optional<uint64_t> identify();
public:
    explicit WakeRadio(const Bond& bond);
    ~WakeRadio();
    WakePoll poll(std::optional<int> cadence, bool reload);
};
}
