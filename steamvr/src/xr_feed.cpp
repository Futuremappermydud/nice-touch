#include "xr_feed.h"

#include <openvr_driver.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace nice_touch {

// IVRBlockQueue_005, as driver_cv uses it. It is not in the public openvr_driver.h; the
// method order matches VR_IVRBlockQueue_FnTable in openvr_capi.h.
// It must not be declared in an anonymous namespace: GCC would then know no class derives
// from it and turn every call into __cxa_pure_virtual.
class IVRBlockQueue {
public:
    virtual int Create(uint64_t *queue, const char *path, uint32_t data_size, uint32_t header_size, uint32_t count,
                       uint32_t flags) = 0;
    virtual int Connect(uint64_t *queue, const char *path) = 0;
    virtual int Destroy(uint64_t queue) = 0;
    virtual int AcquireWriteOnlyBlock(uint64_t queue, uint64_t *block, void **buffer) = 0;
    virtual int ReleaseWriteOnlyBlock(uint64_t queue, uint64_t block) = 0;
    virtual int WaitAndAcquireReadOnlyBlock(uint64_t queue, uint64_t *block, void **buffer, int read_type,
                                            uint32_t timeout_ms) = 0;
    virtual int AcquireReadOnlyBlock(uint64_t queue, uint64_t *block, void **buffer, int read_type) = 0;
    virtual int ReleaseReadOnlyBlock(uint64_t queue, uint64_t block) = 0;
    virtual int QueueHasReader(uint64_t queue, bool *has_readers) = 0;
};

// IVRPaths_002 (method order as VR_IVRPaths_FnTable). driver_cv writes the config sizes and
// serial as properties on the event block's handle before releasing it; XRService reads
// exactly blockDataSize bytes of each JSON field.
class IVRPaths {
public:
    virtual int ReadPathBatch(uint64_t root, void *batch, uint32_t count) = 0;
    virtual int WritePathBatch(uint64_t root, void *batch, uint32_t count) = 0;
    virtual int StringToHandle(uint64_t *handle, const char *path) = 0;
    virtual int HandleToString(uint64_t handle, char *buffer, uint32_t size, uint32_t *used) = 0;
};

namespace {

// PathWrite_t as driver_cv fills it for IVRPaths_002 (0x38 bytes; the u16 at 0x30 is 1).
struct PathWrite {
    uint64_t path;
    uint32_t write_type;  // 0 = set
    uint32_t set_error;
    const void *buffer;
    uint32_t size;
    uint32_t tag;         // 3 = uint64, 5 = string
    uint32_t error;
    uint32_t pad;
    const char *path_string;
    uint16_t flag;
    uint8_t pad2[6];
};
static_assert(sizeof(PathWrite) == 0x38);

constexpr int kQueueAlreadyExists = 1;
constexpr int kReadLatest = 0;
constexpr uint32_t kOwnerIsReader = 1;
constexpr uint32_t kHeaderSize = 512;
constexpr uint32_t kBlocks = 4;
constexpr uint32_t kDataSize = 48;
constexpr uint32_t kEventSize = 24592;  // 16-byte header + two 0x3000-byte JSON fields
constexpr uint32_t kJsonField = 0x3000;
constexpr uint32_t kEventConnected = 1;
constexpr uint32_t kEventDisconnected = 0;  // driver_cv WriteConnectionOrDisconnectionInBQ(id, 0)

IVRBlockQueue *g_block_queue = nullptr;
IVRPaths *g_paths = nullptr;

int WriteBlockProperty(uint64_t block, const char *path, const void *value, uint32_t size, uint32_t tag) {
    if (!g_paths) return -1;
    uint64_t handle = 0;
    int r = g_paths->StringToHandle(&handle, path);
    if (r != 0) return r;
    PathWrite w{};
    w.path = handle;
    w.buffer = value;
    w.size = size;
    w.tag = tag;
    w.flag = 1;
    r = g_paths->WritePathBatch(block, &w, 1);
    return r != 0 ? r : (int)w.error;
}

void Log(const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (vr::VRDriverLog()) vr::VRDriverLog()->Log(text);
    // Also to a file that survives vrserver restarts (experimental feed only).
    if (FILE *f = std::fopen("/tmp/nice-touch-xrfeed.log", "a")) {
        timespec ts{};
        clock_gettime(CLOCK_REALTIME, &ts);
        std::fprintf(f, "%ld.%06ld %s", (long)ts.tv_sec, ts.tv_nsec / 1000, text);
        std::fclose(f);
    }
}

// "device_serial_number" from the config JSON, without a JSON parser.
std::string SerialFrom(const std::string &json) {
    size_t k = json.find("\"device_serial_number\"");
    if (k == std::string::npos) return {};
    size_t a = json.find('"', json.find(':', k) + 1);
    size_t b = a == std::string::npos ? a : json.find('"', a + 1);
    return b == std::string::npos ? std::string() : json.substr(a + 1, b - a - 1);
}

IVRBlockQueue *Queue(void *iface) { return static_cast<IVRBlockQueue *>(iface); }

}  // namespace

void XrLog(const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    Log("%s", text);
}

void XrFetchInterfaces() {
    vr::EVRInitError error = vr::VRInitError_None;
    void *iface = vr::VRDriverContext()->GetGenericInterface("IVRBlockQueue_005", &error);
    Log("nice_touch: IVRBlockQueue_005 %p vtable %p (%d)\n", iface, iface ? *(void **)iface : nullptr, error);
    if (iface && !error) g_block_queue = static_cast<IVRBlockQueue *>(iface);
    error = vr::VRInitError_None;
    void *paths = vr::VRDriverContext()->GetGenericInterface("IVRPaths_002", &error);
    Log("nice_touch: IVRPaths_002 %p (%d)\n", paths, error);
    if (paths && !error) g_paths = static_cast<IVRPaths *>(paths);
}

void XrSelfTest(const char *path) {
    vr::EVRInitError error = vr::VRInitError_None;
    void *late = vr::VRDriverContext()->GetGenericInterface("IVRBlockQueue_005", &error);
    Log("nice_touch: selftest iface %p vtable %p; late lookup %p vtable %p\n", (void *)g_block_queue,
        g_block_queue ? *(void **)g_block_queue : nullptr, late, late ? *(void **)late : nullptr);
    if (!g_block_queue) return;
    uint64_t q = 0;
    Log("nice_touch: selftest create %s\n", path);
    int r = g_block_queue->Create(&q, path, 48, 512, 4, 0);
    Log("nice_touch: selftest create -> %d handle %llx\n", r, (unsigned long long)q);
    if (r != 0) return;
    uint64_t b = 0;
    void *buf = nullptr;
    r = g_block_queue->AcquireWriteOnlyBlock(q, &b, &buf);
    Log("nice_touch: selftest acquire -> %d %p\n", r, buf);
    if (r == 0) g_block_queue->ReleaseWriteOnlyBlock(q, b);
    r = g_block_queue->Destroy(q);
    Log("nice_touch: selftest destroy -> %d\n", r);
}

double MonotonicToRaw() {
    timespec a{}, raw{}, b{};
    clock_gettime(CLOCK_MONOTONIC, &a);
    clock_gettime(CLOCK_MONOTONIC_RAW, &raw);
    clock_gettime(CLOCK_MONOTONIC, &b);
    double mono = (a.tv_sec + b.tv_sec) * 0.5 + (a.tv_nsec + b.tv_nsec) * 0.5e-9;
    return raw.tv_sec + raw.tv_nsec * 1e-9 - mono;
}

bool XrFeed::OpenQueue(const char *path, uint32_t data, uint32_t count, uint32_t flags, bool may_create,
                       uint64_t *handle, bool *created) {
    // Join first: creating a queue someone else already owns is never what we want.
    *created = false;
    int r = Queue(iface_)->Connect(handle, path);
    if (r == 0) {
        Log("nice_touch: xrservice queue %s: joined\n", path);
        return true;
    }
    if (!may_create) {
        if (!waiting_logged_) Log("nice_touch: waiting for driver_cv to create %s (%d)\n", path, r);
        waiting_logged_ = true;
        return false;
    }
    r = Queue(iface_)->Create(handle, path, data, kHeaderSize, count, flags);
    *created = r == 0;
    if (r == kQueueAlreadyExists) r = Queue(iface_)->Connect(handle, path);
    Log("nice_touch: xrservice queue %s: %s (%d)\n", path, *created ? "created" : r == 0 ? "joined" : "failed", r);
    return r == 0;
}

bool XrFeed::Start(uint32_t id, uint64_t hwid, const std::string &config_json, bool join_shared) {
    Stop();
    if (config_json.size() >= kJsonField) {
        Log("nice_touch: xrservice config is %zu bytes, too long\n", config_json.size());
        return false;
    }
    iface_ = g_block_queue;
    if (!iface_) {
        Log("nice_touch: no IVRBlockQueue_005 from Init\n");
        return false;
    }
    id_ = id;
    hwid_ = hwid;
    config_ = config_json;
    serial_ = SerialFrom(config_json);
    char pose_path[64];
    snprintf(pose_path, sizeof(pose_path), "/xrservice/controller_%u/pose", id);
    if (!OpenQueue("/xrservice/controller/data", kDataSize, kBlocks, 0, !join_shared, &data_, &data_created_) ||
        !OpenQueue("/xrservice/controller/event", kEventSize, kBlocks, 0, !join_shared, &event_, &event_created_) ||
        !OpenQueue(pose_path, sizeof(XrPose), kBlocks, kOwnerIsReader, true, &pose_, &pose_created_)) {
        Stop();
        return false;
    }
    Log("nice_touch: xrservice feed started for device %u\n", id);
    waiting_logged_ = false;
    running_ = true;
    if (!SetConnected(true)) {
        Stop();
        return false;
    }
    Log("nice_touch: sent controller %u config to xrservice (%zu bytes)\n", id, config_.size());
    return true;
}

bool XrFeed::SetConnected(bool connected) {
    if (!running_) return false;
    if (connected == connected_) return true;
    if (!SendEvent(connected ? kEventConnected : kEventDisconnected)) return false;
    connected_ = connected;
    return true;
}

bool XrFeed::Resend(const std::string &config_json) {
    if (!running_ || config_json.size() >= kJsonField) return false;
    config_ = config_json;
    serial_ = SerialFrom(config_json);
    bool ok = SetConnected(false) && SetConnected(true);
    Log("nice_touch: resent controller %u config (%zu bytes): %d\n", id_, config_.size(), ok);
    return ok;
}

bool XrFeed::SendEvent(uint32_t type) {
    uint64_t block = 0;
    void *buffer = nullptr;
    int r = Queue(iface_)->AcquireWriteOnlyBlock(event_, &block, &buffer);
    Log("nice_touch: event block %d %p\n", r, buffer);
    if (r != 0 || !buffer) {
        Log("nice_touch: xrservice event block unavailable (%d)\n", r);
        return false;
    }
    auto *bytes = static_cast<uint8_t *>(buffer);
    std::memset(bytes, 0, kEventSize);
    std::memcpy(bytes + 0, &id_, 4);
    std::memcpy(bytes + 4, &type, 4);
    std::memcpy(bytes + 8, &hwid_, 8);
    if (type == kEventConnected) {
        uint64_t size = config_.size();
        int a = WriteBlockProperty(block, "/controllerOnboardConfigData/blockDataSize", &size, 8, 3);
        int b = WriteBlockProperty(block, "/controllerDefaultConfigData/blockDataSize", &size, 8, 3);
        int c = WriteBlockProperty(block, "/controllerConfigData/deviceSerialNumber", serial_.c_str(),
                                   serial_.size() + 1, 5);
        Log("nice_touch: block properties %d %d %d\n", a, b, c);
        std::memcpy(bytes + 16, config_.data(), config_.size());               // "onboard"
        std::memcpy(bytes + 16 + kJsonField, config_.data(), config_.size());  // "default"
    }
    Queue(iface_)->ReleaseWriteOnlyBlock(event_, block);
    return true;
}

void XrFeed::PushImu(double time, const float accel[3], const float gyro[3]) {
    if (!connected_) return;
    uint64_t block = 0;
    void *buffer = nullptr;
    if (Queue(iface_)->AcquireWriteOnlyBlock(data_, &block, &buffer) != 0 || !buffer) return;
    auto *bytes = static_cast<uint8_t *>(buffer);
    std::memset(bytes, 0, kDataSize);
    uint32_t type = 0;
    std::memcpy(bytes + 0, &id_, 4);
    std::memcpy(bytes + 4, &type, 4);
    std::memcpy(bytes + 8, &time, 8);
    std::memcpy(bytes + 16, accel, 12);
    std::memcpy(bytes + 28, gyro, 12);
    Queue(iface_)->ReleaseWriteOnlyBlock(data_, block);
    ++imu_count_;
}

bool XrFeed::ReadPose(XrPose *out) {
    if (!connected_) return false;
    uint64_t block = 0;
    void *buffer = nullptr;
    if (Queue(iface_)->AcquireReadOnlyBlock(pose_, &block, &buffer, kReadLatest) != 0 || !buffer) return false;
    std::memcpy(out, buffer, sizeof(*out));
    Queue(iface_)->ReleaseReadOnlyBlock(pose_, block);
    return out->id == id_;
}

void XrFeed::Stop() {
    if (!iface_) return;
    if (connected_) SetConnected(false);
    running_ = connected_ = false;
    // Only tear down what this driver created; driver_cv owns the rest.
    if (pose_created_) Queue(iface_)->Destroy(pose_);
    if (event_created_) Queue(iface_)->Destroy(event_);
    if (data_created_) Queue(iface_)->Destroy(data_);
    data_ = event_ = pose_ = 0;
    data_created_ = event_created_ = pose_created_ = false;
    iface_ = nullptr;
}

}  // namespace nice_touch
