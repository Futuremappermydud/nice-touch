#include "exposure_tap.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <ctime>

#include "xr_feed.h"

namespace nice_touch {
namespace {

// driver_cv.so (SteamVR build of 2026-12-04): the vtable slot holding
// CCVTrackedHMDDriverShared::onAddFutureControllerCameraExposureTimings (0xd5808), which
// takes (this, double start, double end) and broadcasts them to the controllers' LED control.
constexpr uintptr_t kSlotOffset = 0x4b3de8;
constexpr uintptr_t kHandlerOffset = 0xd5808;

using Handler = bool (*)(void *, double, double);

std::atomic<Handler> original{nullptr};
void **slot = nullptr;
ExposureRing *ring = nullptr;
std::atomic<uint64_t> calls{0};

double RawNow() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

bool Hook(void *self, double start, double end) {
    double received = RawNow();
    uint64_t n = calls.fetch_add(1) + 1;
    if (ring) {
        ExposureEntry &e = ring->entries[(n - 1) % 64];
        e.start = start;
        e.end = end;
        e.received = received;
        __atomic_store_n(&ring->count, n, __ATOMIC_RELEASE);
    }
    if (n <= 3 || n % 3000 == 0)
        XrLog("nice_touch: exposure #%llu %.9f %.9f (received %.6f)\n", (unsigned long long)n, start, end, received);
    Handler next = original.load();
    return next ? next(self, start, end) : true;
}

int FindBase(dl_phdr_info *info, size_t, void *out) {
    const char *name = info->dlpi_name;
    if (name && std::strstr(name, "/driver_cv.so")) {
        *static_cast<uintptr_t *>(out) = info->dlpi_addr;
        return 1;
    }
    return 0;
}

}  // namespace

bool ExposureTapInstall() {
    if (slot) return true;
    uintptr_t base = 0;
    dl_iterate_phdr(FindBase, &base);
    if (!base) return false;
    void **target = reinterpret_cast<void **>(base + kSlotOffset);
    if (reinterpret_cast<uintptr_t>(*target) != base + kHandlerOffset) {
        XrLog("nice_touch: exposure tap: driver_cv slot holds %p, not the expected handler; not hooking\n", *target);
        slot = reinterpret_cast<void **>(1);  // do not try again
        return false;
    }
    int fd = open("/dev/shm/nice-touch-exposure", O_RDWR | O_CREAT, 0644);
    if (fd >= 0) {
        if (ftruncate(fd, sizeof(ExposureRing)) == 0) {
            void *map = mmap(nullptr, sizeof(ExposureRing), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (map != MAP_FAILED) {
                ring = static_cast<ExposureRing *>(map);
                std::memset(ring, 0, sizeof(*ring));
                ring->version = 1;
                ring->magic = kExposureMagic;
            }
        }
        close(fd);
    }
    long page = sysconf(_SC_PAGESIZE);
    uintptr_t start = reinterpret_cast<uintptr_t>(target) & ~(page - 1);
    if (mprotect(reinterpret_cast<void *>(start), page, PROT_READ | PROT_WRITE) != 0) {
        XrLog("nice_touch: exposure tap: mprotect failed\n");
        slot = reinterpret_cast<void **>(1);
        return false;
    }
    original.store(reinterpret_cast<Handler>(*target));
    __atomic_store_n(target, reinterpret_cast<void *>(&Hook), __ATOMIC_RELEASE);
    slot = target;
    XrLog("nice_touch: exposure tap installed at driver_cv+0x%lx\n", (unsigned long)kSlotOffset);
    return true;
}

void ExposureTapRemove() {
    if (!slot || slot == reinterpret_cast<void **>(1)) return;
    // vrserver keeps calling through this vtable after the driver is unloaded.
    __atomic_store_n(slot, reinterpret_cast<void *>(original.load()), __ATOMIC_RELEASE);
    slot = nullptr;
    usleep(50000);  // let a call already inside Hook finish
}

uint64_t ExposureTapCount() { return calls.load(); }

}  // namespace nice_touch
