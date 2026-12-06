// Diagnostic only: logs IVRBlockQueue traffic on "controller" queues inside vrserver.
// Enabled when /tmp/qtap/enable exists at driver Init. Patches the shared IVRBlockQueue_005
// vtable so that calls from every driver (driver_cv included) pass through these hooks.
#include "qtap.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

namespace nice_touch {
namespace {

using Handle = uint64_t;
using CreateFn = int (*)(void *, Handle *, const char *, uint32_t, uint32_t, uint32_t, uint32_t);
using ConnectFn = int (*)(void *, Handle *, const char *);
using DestroyFn = int (*)(void *, Handle);
using AcqWFn = int (*)(void *, Handle, Handle *, void **);
using RelWFn = int (*)(void *, Handle, Handle);
using WaitAcqRFn = int (*)(void *, Handle, Handle *, void **, int, uint32_t);
using AcqRFn = int (*)(void *, Handle, Handle *, void **, int);
using RelRFn = int (*)(void *, Handle, Handle);

CreateFn real_create;
ConnectFn real_connect;
AcqWFn real_acq_w;
RelWFn real_rel_w;
WaitAcqRFn real_wait_acq_r;
AcqRFn real_acq_r;
RelRFn real_rel_r;

std::mutex mu;
void **patched_vtable;
void *original[8];
FILE *out;
std::map<Handle, std::string> names;           // queue handle -> path
std::map<std::pair<Handle, Handle>, void *> bufs;  // (queue, block) -> buffer
const size_t kDump = 1024;

double Now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

void Dump(const char *tag, Handle q, Handle b, void *buf, void *caller) {
    unsigned char tmp[kDump];
    iovec local{tmp, kDump}, remote{buf, kDump};
    ssize_t n = buf ? process_vm_readv(getpid(), &local, 1, &remote, 1, 0) : -1;
    while (n > 0 && tmp[n - 1] == 0) n--;
    std::lock_guard<std::mutex> lock(mu);
    auto it = names.find(q);
    if (it == names.end() || !out) return;
    std::fprintf(out, "%.6f %s %s q=%llx b=%llx caller=%p len=%zd ", Now(), tag, it->second.c_str(),
                 (unsigned long long)q, (unsigned long long)b, caller, n);
    for (ssize_t i = 0; i < n; i++) std::fprintf(out, "%02x", tmp[i]);
    std::fputc('\n', out);
    std::fflush(out);
}

void Note(const char *what, const char *path, Handle h, int r, void *caller, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, uint32_t d = 0) {
    std::lock_guard<std::mutex> lock(mu);
    if (r == 0 && path && std::strstr(path, "controller")) names[h] = path;
    if (out) {
        std::fprintf(out, "%.6f %s %s h=%llx r=%d %u %u %u %u caller=%p\n", Now(), what, path ? path : "?",
                     (unsigned long long)h, r, a, b, c, d, caller);
        std::fflush(out);
    }
}

int HCreate(void *self, Handle *h, const char *path, uint32_t data, uint32_t hdr, uint32_t count, uint32_t flags) {
    int r = real_create(self, h, path, data, hdr, count, flags);
    Note("create", path, h ? *h : 0, r, __builtin_return_address(0), data, hdr, count, flags);
    return r;
}
int HConnect(void *self, Handle *h, const char *path) {
    int r = real_connect(self, h, path);
    Note("connect", path, h ? *h : 0, r, __builtin_return_address(0));
    return r;
}
int HAcqW(void *self, Handle q, Handle *b, void **buf) {
    int r = real_acq_w(self, q, b, buf);
    if (r == 0) { std::lock_guard<std::mutex> lock(mu); bufs[{q, *b}] = *buf; }
    return r;
}
int HRelW(void *self, Handle q, Handle b) {
    void *buf = nullptr;
    { std::lock_guard<std::mutex> lock(mu); auto it = bufs.find({q, b}); if (it != bufs.end()) { buf = it->second; bufs.erase(it); } }
    Dump("write", q, b, buf, __builtin_return_address(0));
    return real_rel_w(self, q, b);
}
int HWaitAcqR(void *self, Handle q, Handle *b, void **buf, int type, uint32_t timeout) {
    int r = real_wait_acq_r(self, q, b, buf, type, timeout);
    if (r == 0) { std::lock_guard<std::mutex> lock(mu); bufs[{q, *b}] = *buf; }
    return r;
}
int HAcqR(void *self, Handle q, Handle *b, void **buf, int type) {
    int r = real_acq_r(self, q, b, buf, type);
    if (r == 0) { std::lock_guard<std::mutex> lock(mu); bufs[{q, *b}] = *buf; }
    return r;
}
int HRelR(void *self, Handle q, Handle b) {
    void *buf = nullptr;
    { std::lock_guard<std::mutex> lock(mu); auto it = bufs.find({q, b}); if (it != bufs.end()) { buf = it->second; bufs.erase(it); } }
    Dump("read", q, b, buf, __builtin_return_address(0));
    return real_rel_r(self, q, b);
}

}  // namespace

void QtapInstall(vr::IVRDriverContext *context) {
    struct stat st;
    if (stat("/tmp/qtap/enable", &st) != 0) return;
    vr::EVRInitError err = vr::VRInitError_None;
    void *iface = context->GetGenericInterface("IVRBlockQueue_005", &err);
    out = std::fopen("/tmp/qtap/log", "a");
    if (!iface || !out) return;
    void **vtable = *reinterpret_cast<void ***>(iface);
    long page = sysconf(_SC_PAGESIZE);
    uintptr_t start = reinterpret_cast<uintptr_t>(vtable) & ~(page - 1);
    if (mprotect(reinterpret_cast<void *>(start), 2 * page, PROT_READ | PROT_WRITE) != 0) {
        std::fprintf(out, "mprotect failed\n");
        return;
    }
    for (int i = 0; i < 8; i++) original[i] = vtable[i];
    patched_vtable = vtable;
    real_create = reinterpret_cast<CreateFn>(vtable[0]);
    real_connect = reinterpret_cast<ConnectFn>(vtable[1]);
    real_acq_w = reinterpret_cast<AcqWFn>(vtable[3]);
    real_rel_w = reinterpret_cast<RelWFn>(vtable[4]);
    real_wait_acq_r = reinterpret_cast<WaitAcqRFn>(vtable[5]);
    real_acq_r = reinterpret_cast<AcqRFn>(vtable[6]);
    real_rel_r = reinterpret_cast<RelRFn>(vtable[7]);
    vtable[0] = reinterpret_cast<void *>(&HCreate);
    vtable[1] = reinterpret_cast<void *>(&HConnect);
    vtable[3] = reinterpret_cast<void *>(&HAcqW);
    vtable[4] = reinterpret_cast<void *>(&HRelW);
    vtable[5] = reinterpret_cast<void *>(&HWaitAcqR);
    vtable[6] = reinterpret_cast<void *>(&HAcqR);
    vtable[7] = reinterpret_cast<void *>(&HRelR);
    std::fprintf(out, "%.6f installed iface=%p vtable=%p\n", Now(), iface, (void *)vtable);
    std::fflush(out);
}

void QtapRemove() {
    // vrserver keeps calling through this vtable after the driver is unloaded.
    if (!patched_vtable) return;
    for (int i = 0; i < 8; i++) patched_vtable[i] = original[i];
    patched_vtable = nullptr;
    if (out) std::fclose(out);
    out = nullptr;
}

}  // namespace nice_touch
