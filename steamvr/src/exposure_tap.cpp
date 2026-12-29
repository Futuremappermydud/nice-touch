#include "exposure_tap.h"

#include <dlfcn.h>
#include <dirent.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <cstdlib>
#include <string>
#include <vector>

#include "xr_feed.h"

namespace nice_touch {
namespace {

// CCVTrackedHMDDriverShared::onAddFutureControllerCameraExposureTimings in driver_cv.so takes
// (this, double start, double end) and broadcasts them to the controllers' LED control. The driver
// wraps its vtable slot. FindSlot locates it in any build; these are its offsets in the SteamVR build of
// 2026-11-25, used only if the search fails.
constexpr uintptr_t kSlotOffset = 0x4b3de8;
constexpr uintptr_t kHandlerOffset = 0xd5808;
constexpr char kHandlerName[] = "onAddFutureControllerCameraExposureTimings";

using Handler = bool (*)(void *, double, double);

std::atomic<Handler> original{nullptr};
void **slot = nullptr;
ExposureRing *ring = nullptr;
std::atomic<uint64_t> calls{0};
int sync_socket = -1;
std::string sync_path;

int TimeSyncLine() {
    DIR *directory = opendir("/proc/self/fd");
    if (!directory) return -1;
    int fd = -1;
    while (dirent *entry = readdir(directory)) {
        char link[64]{};
        if (readlinkat(dirfd(directory), entry->d_name, link, sizeof(link) - 1) < 0 ||
            std::strcmp(link, "anon_inode:gpio-linehandle") != 0) continue;
        if (fd >= 0) {
            fd = -1;  // This driver expects exactly one v1 GPIO output handle.
            break;
        }
        fd = std::atoi(entry->d_name);
    }
    closedir(directory);
    return fd;
}

void OpenTimeSyncSocket() {
    const char *runtime = std::getenv("XDG_RUNTIME_DIR");
    if (!runtime) return;
    sync_path = std::string(runtime) + "/nice-touch-time-sync";
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (sync_path.size() >= sizeof(address.sun_path)) return;
    std::memcpy(address.sun_path, sync_path.c_str(), sync_path.size() + 1);
    sync_socket = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sync_socket < 0) return;
    unlink(sync_path.c_str());  // stale socket from an unclean vrserver exit
    if (bind(sync_socket, reinterpret_cast<sockaddr *>(&address), sizeof(address)) ||
        listen(sync_socket, 1)) {
        close(sync_socket);
        sync_socket = -1;
    }
}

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

struct Segment {
    uintptr_t start, size;
    uint32_t flags;
};
struct Image {
    uintptr_t base = 0;
    std::vector<Segment> segments;
};

int FindImage(dl_phdr_info *info, size_t, void *out) {
    const char *name = info->dlpi_name;
    if (!name || !std::strstr(name, "/driver_cv.so")) return 0;
    auto &image = *static_cast<Image *>(out);
    image.base = info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto &header = info->dlpi_phdr[i];
        if (header.p_type == PT_LOAD) image.segments.push_back({image.base + header.p_vaddr, header.p_memsz, header.p_flags});
    }
    return 1;
}

// The handler's vtable slot, found without build-specific offsets (issue #4: a SteamVR update moves them,
// and without exposure times the Touch Plus LEDs never line up with the cameras). The handler loads its
// own name for logging within its first instructions (adrp + add), so its slot is the one pointer in a
// writable segment that points at most 64 bytes before code computing that string's address.
void **FindSlot(const Image &image) {
    std::vector<uintptr_t> names, references;
    for (const auto &segment : image.segments) {
        if (segment.flags & PF_W) continue;
        const char *begin = reinterpret_cast<const char *>(segment.start), *end = begin + segment.size;
        for (const char *at = begin; (at = static_cast<const char *>(memmem(at, end - at, kHandlerName, sizeof(kHandlerName))));
             ++at)
            if (at == begin || at[-1] == 0) names.push_back(reinterpret_cast<uintptr_t>(at));
    }
    if (names.empty()) return nullptr;
    for (const auto &segment : image.segments) {
        if (!(segment.flags & PF_X)) continue;
        const auto *code = reinterpret_cast<const uint32_t *>(segment.start);
        const size_t count = segment.size / 4;
        for (size_t i = 0; i < count; ++i) {
            const uint32_t adrp = code[i];
            if ((adrp & 0x9f000000) != 0x90000000) continue;
            const uint32_t reg = adrp & 31;
            int64_t pages = ((adrp >> 29) & 3) | (((adrp >> 5) & 0x7ffff) << 2);
            if (pages & (1 << 20)) pages -= 1 << 21;
            const uintptr_t page = (reinterpret_cast<uintptr_t>(code + i) & ~uintptr_t(0xfff)) + (pages << 12);
            for (size_t j = 1; j <= 8 && i + j < count; ++j) {
                const uint32_t add = code[i + j];
                if ((add & 0xff800000) != 0x91000000 || ((add >> 5) & 31) != reg) continue;
                const uintptr_t target = page + (((add >> 10) & 0xfff) << ((add >> 22) & 1 ? 12 : 0));
                if (std::find(names.begin(), names.end(), target) != names.end())
                    references.push_back(reinterpret_cast<uintptr_t>(code + i));
                break;
            }
        }
    }
    const auto executable = [&](uintptr_t address) {
        for (const auto &segment : image.segments)
            if ((segment.flags & PF_X) && address >= segment.start && address < segment.start + segment.size) return true;
        return false;
    };
    void **found = nullptr;
    int matches = 0;
    for (const auto &segment : image.segments) {
        if (!(segment.flags & PF_W)) continue;
        auto **entries = reinterpret_cast<void **>(segment.start);
        for (size_t i = 0; i < segment.size / sizeof(void *); ++i) {
            const auto value = reinterpret_cast<uintptr_t>(entries[i]);
            if (value % 4 || !executable(value)) continue;
            for (uintptr_t reference : references) {
                if (value <= reference && reference - value <= 64) {
                    found = entries + i;
                    ++matches;
                    break;
                }
            }
        }
    }
    return matches == 1 ? found : nullptr;
}

}  // namespace

bool ExposureTapInstall() {
    if (slot) return slot != reinterpret_cast<void **>(1);  // 1: gave up
    Image image;
    dl_iterate_phdr(FindImage, &image);
    const uintptr_t base = image.base;
    if (!base) return false;
    void **target = FindSlot(image);
    const char *how = "found by search";
    if (!target) {
        how = "known offsets";
        auto **known = reinterpret_cast<void **>(base + kSlotOffset);
        bool inside = false;
        for (const auto &segment : image.segments)
            inside |= (segment.flags & PF_W) && base + kSlotOffset + sizeof(void *) <= segment.start + segment.size &&
                      base + kSlotOffset >= segment.start;
        if (!inside || reinterpret_cast<uintptr_t>(*known) != base + kHandlerOffset) {
            // The driver can run this while vrserver is still loading driver_cv: the image is mapped but its
            // vtables aren't relocated yet, so neither the search nor the known offsets match. Seen on the Frame
            // (tap at 03:04:54.866, "Loaded server driver cv" at .892): a give-up there left Touch Plus tracking
            // off for the whole session. The caller retries every second; give up only after 30 tries.
            static int attempts;
            if (++attempts < 30) return false;
            XrLog("nice_touch: exposure tap: couldn't find driver_cv's exposure handler in this SteamVR build; "
                  "Touch Plus camera tracking is off\n");
            slot = reinterpret_cast<void **>(1);  // do not try again
            return false;
        }
        target = known;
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
    OpenTimeSyncSocket();
    XrLog("nice_touch: exposure tap installed at driver_cv+0x%lx (handler driver_cv+0x%lx, %s)\n",
          (unsigned long)(reinterpret_cast<uintptr_t>(target) - base),
          (unsigned long)(reinterpret_cast<uintptr_t>(original.load()) - base), how);
    return true;
}

void ExposureTapRemove() {
    if (sync_socket >= 0) {
        close(sync_socket);
        unlink(sync_path.c_str());
        sync_socket = -1;
    }
    if (!slot || slot == reinterpret_cast<void **>(1)) return;
    // vrserver keeps calling through this vtable after the driver is unloaded.
    __atomic_store_n(slot, reinterpret_cast<void *>(original.load()), __ATOMIC_RELEASE);
    slot = nullptr;
    usleep(50000);  // let a call already inside Hook finish
}

uint64_t ExposureTapCount() { return calls.load(); }

void ServeTimeSyncLine() {
    if (sync_socket < 0) return;
    int peer = accept4(sync_socket, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (peer < 0) return;
    ucred credentials{};
    socklen_t size = sizeof(credentials);
    if (getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &credentials, &size) == 0 &&
        credentials.uid == geteuid()) {
        int fd = TimeSyncLine();
        if (fd >= 0) {
            char marker = 'T';
            iovec payload{&marker, 1};
            alignas(cmsghdr) char ancillary[CMSG_SPACE(sizeof(fd))]{};
            msghdr message{};
            message.msg_iov = &payload;
            message.msg_iovlen = 1;
            message.msg_control = ancillary;
            message.msg_controllen = sizeof(ancillary);
            cmsghdr *header = CMSG_FIRSTHDR(&message);
            header->cmsg_level = SOL_SOCKET;
            header->cmsg_type = SCM_RIGHTS;
            header->cmsg_len = CMSG_LEN(sizeof(fd));
            std::memcpy(CMSG_DATA(header), &fd, sizeof(fd));
            sendmsg(peer, &message, MSG_NOSIGNAL);
        }
    }
    close(peer);
}

}  // namespace nice_touch
