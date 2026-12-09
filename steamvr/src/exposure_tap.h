// Receives XRService's controller-camera exposure times inside vrserver by wrapping
// driver_cv's onAddFutureControllerCameraExposureTimings vtable slot, and publishes them
// to /dev/shm/nice-touch-exposure for the service's LED phase lock.
#pragma once
#include <cstdint>

namespace nice_touch {

struct ExposureEntry {
    double start;     // exposure start as XRService sends it
    double end;       // exposure end
    double received;  // CLOCK_MONOTONIC_RAW when vrserver got it
    double reserved;
};

struct ExposureRing {
    uint32_t magic;    // kExposureMagic
    uint32_t version;  // 1
    uint64_t count;    // entries written; the newest is entries[(count - 1) % 64]
    ExposureEntry entries[64];
};
static_assert(sizeof(ExposureRing) == 16 + 64 * 32);

constexpr uint32_t kExposureMagic = 0x5845544e;  // "NTEX"

// Tries to install the hook; returns true once installed. Safe to call repeatedly.
bool ExposureTapInstall();
// Restores driver_cv's vtable slot.
void ExposureTapRemove();
// Number of exposure callbacks seen.
uint64_t ExposureTapCount();
// Pass driver_cv's GPIO handle to the same-user radio service over a Unix socket.
void ServeTimeSyncLine();

}  // namespace nice_touch
