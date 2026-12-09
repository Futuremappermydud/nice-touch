// Lets driver_cv join the shared XRService controller queues when nice_touch created them first.
//
// driver_cv's first Frame controller Creates /xrservice/controller/data and /event and gives up
// on that controller if Create says the queue already exists
// (docs/stock-roy-coexistence-handoff.md). When the Quest controllers come first, nice_touch has
// already created both queues with driver_cv's sizes. This hook patches IVRBlockQueue_005::Create
// in the vtable all drivers share inside vrserver: for those two paths, "already exists" becomes
// a Connect, so driver_cv joins the queue XRService already reads, and the Frame and Quest
// controllers can take turns on Roy without restarting SteamVR.
#include "queue_share.h"

#include <cstdint>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

#include "xr_feed.h"

namespace nice_touch {
namespace {

using Handle = uint64_t;
using CreateFn = int (*)(void *, Handle *, const char *, uint32_t, uint32_t, uint32_t, uint32_t);
using ConnectFn = int (*)(void *, Handle *, const char *);

constexpr int kAlreadyExists = 1;
constexpr const char *kShared[] = {"/xrservice/controller/data", "/xrservice/controller/event"};

void **g_vtable = nullptr;
CreateFn g_previous = nullptr;

bool IsShared(const char *path) {
    if (!path) return false;
    for (const char *shared : kShared) {
        if (std::strcmp(path, shared) == 0) return true;
    }
    return false;
}

int CreateOrJoin(void *self, Handle *queue, const char *path, uint32_t data, uint32_t header, uint32_t count,
                 uint32_t flags) {
    int r = g_previous(self, queue, path, data, header, count, flags);
    if (r != kAlreadyExists || !IsShared(path) || !g_vtable) return r;
    auto connect = reinterpret_cast<ConnectFn>(g_vtable[1]);
    int joined = connect(self, queue, path);
    XrLog("nice_touch: %s already existed; joined it for the caller (%d)\n", path, joined);
    return joined == 0 ? 0 : r;
}

}  // namespace

void QueueShareInstall(vr::IVRDriverContext *context) {
    if (g_vtable) return;
    vr::EVRInitError err = vr::VRInitError_None;
    void *iface = context->GetGenericInterface("IVRBlockQueue_005", &err);
    if (!iface) {
        XrLog("nice_touch: queue sharing off: no IVRBlockQueue_005 (%d)\n", err);
        return;
    }
    void **vtable = *reinterpret_cast<void ***>(iface);
    long page = sysconf(_SC_PAGESIZE);
    uintptr_t start = reinterpret_cast<uintptr_t>(vtable) & ~(page - 1);
    if (mprotect(reinterpret_cast<void *>(start), 2 * page, PROT_READ | PROT_WRITE) != 0) {
        XrLog("nice_touch: queue sharing off: mprotect failed\n");
        return;
    }
    g_previous = reinterpret_cast<CreateFn>(vtable[0]);
    g_vtable = vtable;
    vtable[0] = reinterpret_cast<void *>(&CreateOrJoin);
    XrLog("nice_touch: queue sharing on\n");
}

void QueueShareRemove() {
    // vrserver keeps calling through this vtable after the driver is unloaded.
    if (!g_vtable) return;
    if (g_vtable[0] == reinterpret_cast<void *>(&CreateOrJoin)) g_vtable[0] = reinterpret_cast<void *>(g_previous);
    g_vtable = nullptr;
}

}  // namespace nice_touch
