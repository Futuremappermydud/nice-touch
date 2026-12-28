#pragma once
#include "common.h"

namespace nt {
// Register 0x24 holds the controller's main firmware version. Meta's libsyncboss reads it on
// every connection: a 28-byte record that starts [u8 major][u8 minor][u16 patch].
constexpr uint8_t firmware_register = 0x24;

// The version in an uplink transport frame, [register][flags][data], or nothing for other frames.
inline std::optional<std::string> firmware_version(const Bytes& frame) {
    constexpr size_t data = 2;
    if (frame.size() < data + 4 || frame[0] != firmware_register) return {};
    const auto patch = read<uint16_t>(frame, data + 2);
    if (!frame[data] && !frame[data + 1] && !patch) return {};
    return std::to_string(frame[data]) + "." + std::to_string(frame[data + 1]) + "." + std::to_string(patch);
}
}
