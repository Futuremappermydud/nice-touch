// Records what an EVPR replay needs: every frame of XRService's four IR tracking cameras, and the
// SteamVR pose of every tracked device at each frame's exposure. Like
// ir_capture.c: it duplicates XRService's V4L2 and DMA-BUF descriptors with pidfd_getfd, so it
// needs kernel.yama.ptrace_scope=0, and the cameras only run while the headset is worn.
//
// usage: evpr-capture OUTDIR [SECONDS] or evpr-capture --live MODEL MAP [--npu SOCKET]
// Writes OUTDIR/<node>-<seq>.pgm, OUTDIR/frames.csv (node,seq,ts_ns,age_ns,width,height,mean,max)
// and OUTDIR/poses.csv (node,seq,device,valid,m00..m23: SteamVR standing-space 3x4 matrices
// at the frame's timestamp).
#include "../evpr/live.h"
#include "../evpr/npu.h"
#include "csid_vc.h"
#include <future>
#include <sys/socket.h>
#include <sys/un.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

template <class T>
T Method(void *object, size_t slot) {
    return reinterpret_cast<T>((*static_cast<void ***>(object))[slot]);
}

struct Pose {
    float matrix[12], velocity[3], angular_velocity[3];
    int result;
    bool valid, connected;
};
static_assert(sizeof(Pose) == 80, "TrackedDevicePose_t");

// The same IVRSystem_026 pose call app/vr.cpp checks before use.
class SteamVr {
public:
    SteamVr() : library_(dlopen("/opt/steamvr/bin/linuxarm64/vrclient.so", RTLD_NOW)) {
        if (!library_) throw std::runtime_error(dlerror());
        using Factory = void *(*)(const char *, int *);
        auto factory = reinterpret_cast<Factory>(dlsym(library_, "VRClientCoreFactory"));
        int error = 0;
        core_ = factory ? factory("IVRClientCore_003", &error) : nullptr;
        if (!core_) throw std::runtime_error("SteamVR has no IVRClientCore_003");
        if (Method<int (*)(void *, int, const char *)>(core_, 0)(core_, 3, nullptr) != 0)  // background app
            throw std::runtime_error("could not join SteamVR (is it running?)");
        void *system = Method<void *(*)(void *, const char *, int *)>(core_, 3)(core_, "IVRSystem_026", &error);
        if (!system) throw std::runtime_error("SteamVR has no IVRSystem_026");
        poses_ = Method<PoseCall>(system, 12);
        const auto *code = reinterpret_cast<const uint32_t *>(poses_);
        if (!(code[0] == 0xf9400005 && code[2] == 0xf940fca5 && code[3] == 0xaa0503f0 && code[4] == 0xd61f0200))
            throw std::runtime_error("SteamVR pose call changed");
        system_ = system;
    }
    ~SteamVr() {
        if (core_) Method<void (*)(void *)>(core_, 1)(core_);
    }
    // Poses in the requested tracking universe, `seconds` from now (negative: in the past).
    template <size_t N>
    void Poses(float seconds, std::array<Pose, N> &out, int universe = 1) {
        poses_(system_, universe, seconds, out.data(), uint32_t(out.size()));
    }

private:
    using PoseCall = void (*)(void *, int, float, Pose *, uint32_t);
    void *library_;
    void *core_ = nullptr, *system_ = nullptr;
    PoseCall poses_ = nullptr;
};

int64_t Now(clockid_t clock) {
    timespec t;
    clock_gettime(clock, &t);
    return t.tv_sec * 1000000000ll + t.tv_nsec;
}

// At most one inference in flight. Capture keeps polling while the CPU/DSP is busy.
class Live {
public:
    evpr::Projection projection;
    Live(const std::string &map, const std::string &model, const std::string &socket)
        : projection(map), model_(model, projection.layout, 4) {
        const bool explicit_socket = !socket.empty() && socket != "auto" && socket != "cpu";
        const std::string target = socket == "cpu" ? std::string()
                                                   : (explicit_socket ? socket : evpr::DefaultBrokerSocket());
        if (!target.empty()) {
            try {
                dsp_ = std::make_unique<evpr::NpuModel>(model_, target, model + ".evpr");
                fprintf(stderr, "EVPR CDSP broker: %s (%s)\n", target.c_str(), dsp_->mode_name().c_str());
            } catch (const std::exception &e) {
                if (explicit_socket) throw;
                fprintf(stderr, "EVPR CDSP broker at %s unavailable (%s); falling back to CPU\n", target.c_str(), e.what());
            }
        } else {
            fprintf(stderr, "EVPR: running on CPU (no hexecutord socket found)\n");
        }
        fd_ = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        address_.sun_family = AF_UNIX;
        const std::string path = evpr::SocketPath();
        if (fd_ < 0 || path.size() >= sizeof address_.sun_path) throw std::runtime_error("cannot open EVPR socket");
        std::memcpy(address_.sun_path, path.c_str(), path.size() + 1);
    }
    ~Live() {
        if (task_.valid()) task_.wait();
        close(fd_);
    }

    void Submit(SteamVr &vr, double time) {
        if (task_.valid()) {
            if (task_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            task_.get();
        }
        const double now = Now(CLOCK_MONOTONIC) * 1e-9;
        if (!(now >= time && now - time < .08)) return;
        if (now >= next_report_) {
            next_report_ = now + .25;
            std::ifstream file("/dev/shm/nice-touch-devices.json");
            report_ = file ? nlohmann::json::parse(file, nullptr, false) : nlohmann::json();
        }
        if (!report_.is_object() || !report_.contains("devices") || now - report_.value("time", 0.) > 1.5) return;
        std::array<Pose, 64> poses{};
        vr.Poses(float(time - now), poses, 2);  // raw tracking universe
        if (!poses[0].valid) return;
        evpr::Inputs in{};
        std::array<evpr::Matrix, 2> rotations{};
        std::array<uint64_t, 2> serials{};
        for (auto &r : in.orientation) r[0] = r[4] = 1;
        for (const auto &entry : report_.at("devices")) {
            const unsigned id = entry.at("index");
            const std::string role = entry.at("role"), serial = entry.at("serial");
            if (id >= poses.size() || !poses[id].connected || !poses[id].valid ||
                entry.at("driver") != "nice_touch" || (role != "right" && role != "left") ||
                serial.size() != 26 || serial.compare(0, 10, "TouchPlus-")) continue;
            const int h = role == "right";
            serials[h] = std::stoull(serial.substr(10), nullptr, 16);
            rotations[h] = evpr::Relative(poses[0].matrix, poses[id].matrix, h);
            for (int i = 0; i < 6; ++i) in.orientation[h][i] = rotations[h][i / 3][i % 3];
        }
        if (!serials[0] && !serials[1]) return;
        projection.Render(in);
        task_ = std::async(std::launch::async, [this, time, head = poses[0], in, serials, rotations] {
            std::optional<std::array<evpr::Pose, 2>> result;
            if (dsp_) {
                try {
                    result = dsp_->TryRun(in);
                    if (!result) return;  // guest turn found Valve holding the CDSP; skip this frame
                } catch (const std::exception &e) {
                    fprintf(stderr, "EVPR CDSP broker failed (%s); falling back to CPU\n", e.what());
                    dsp_.reset();
                    result = model_.Run(in);
                }
            } else {
                result = model_.Run(in);
            }
            for (int h = 0; h < 2; ++h) {
                if (!serials[h]) continue;
                auto m = evpr::Measure((*result)[h], head.matrix, rotations[h], serials[h], h, time);
                if (sendto(fd_, &m, sizeof m, 0, reinterpret_cast<sockaddr *>(&address_), sizeof address_) < 0 &&
                    errno != EAGAIN) throw std::runtime_error(std::string("EVPR driver socket: ") + strerror(errno));
            }
        });
    }

private:
    evpr::Model model_;
    std::unique_ptr<evpr::NpuModel> dsp_;
    std::future<void> task_;
    nlohmann::json report_;
    double next_report_ = 0;
    int fd_;
    sockaddr_un address_{};
};

bool Query(int fd, uint32_t i, v4l2_buffer &b, v4l2_plane *pl) {
    memset(&b, 0, sizeof b);
    memset(pl, 0, sizeof(v4l2_plane) * VIDEO_MAX_PLANES);
    b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    b.memory = V4L2_MEMORY_DMABUF;
    b.index = i;
    b.m.planes = pl;
    b.length = VIDEO_MAX_PLANES;
    return ioctl(fd, VIDIOC_QUERYBUF, &b) == 0;
}

struct Cam {
    std::string node;
    int fd = -1;
    uint32_t width = 0, height = 0, stride = 0;
    int64_t last_ts = 0;
    uint32_t top_seq = 0;
    unsigned vc_watch = 0;
    csid_vc::State vc_vals{};
    bool vc_checked = false, vc_supported = true;
    int frames = 0;
};

void SkipBuffered(Cam &c) {
    v4l2_buffer b;
    v4l2_plane pl[VIDEO_MAX_PLANES];
    for (uint32_t i = 0; i < VIDEO_MAX_FRAME && Query(c.fd, i, b, pl); i++) {
        c.last_ts = std::max<int64_t>(c.last_ts, int64_t(b.timestamp.tv_sec) * 1000000000ll + b.timestamp.tv_usec * 1000ll);
        c.top_seq = std::max(c.top_seq, b.sequence);
    }
}

// Restores VC 1 on csid2's RDI1 when kernel 7.2 resets both upper cameras to VC 0.
// Returns true if a register write happened (callers should drop frames predating the write).
bool CheckCsidVc(Cam &c, std::vector<Cam> &cams) {
    if (!c.vc_supported) return false;
    csid_vc::State cur{}, want{}, after{};
    if (!csid_vc::ReadAll(c.fd, cur)) {
        if (errno == EINVAL || errno == ENOTTY || errno == EOPNOTSUPP) c.vc_supported = false;
        return false;
    }
    const unsigned m = csid_vc::FixUpper(cur, want);
    bool fixed = false;
    if (m) {
        std::string err;
        if (csid_vc::WriteMask(c.fd, want, m, after, true, &err)) {
            fprintf(stderr, "%s: fixed CSID VC filter (%s)\n", c.node.c_str(), csid_vc::Describe(cur, after, m).c_str());
            cur = after;
            fixed = true;
        } else {
            fprintf(stderr, "%s: failed to fix CSID VC filter (%s): %s\n", c.node.c_str(),
                    csid_vc::Describe(cur, want, m).c_str(), err.c_str());
            return false;
        }
    }
    c.vc_watch = csid_vc::Watch(cur);
    c.vc_vals = cur;
    c.vc_checked = true;
    if (fixed) {
        for (Cam &other : cams) {
            if (other.width != c.width || other.height != c.height) continue;
            SkipBuffered(other);
            other.vc_watch = c.vc_watch;
            other.vc_vals = c.vc_vals;
            other.vc_checked = true;
        }
    }
    return fixed;
}

int FindXrService() {
    DIR *d = opendir("/proc");
    if (!d) throw std::runtime_error("cannot read /proc");
    int found = 0;
    while (dirent *e = readdir(d)) {
        char path[300], comm[64] = {};
        snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(comm, sizeof comm, f) && !strncmp(comm, "XRService", 9)) found = atoi(e->d_name);
        fclose(f);
        if (found) break;
    }
    closedir(d);
    return found;
}

}  // namespace

int main(int argc, char **argv) {
    umask(0077);  // recordings and generated model graphs are private
    const bool streaming = argc > 1 && std::string(argv[1]) == "--live";
    if (streaming ? !(argc == 4 || (argc == 6 && std::string(argv[4]) == "--npu")) : (argc < 2 || argc > 3)) {
        fprintf(stderr, "usage: %s OUTDIR [SECONDS] | --live MODEL MAP [--npu SOCKET|auto|cpu]\n", argv[0]);
        return 2;
    }
    try {
        const std::string out = argv[1];
        const double seconds = !streaming && argc > 2 ? atof(argv[2]) : 10.0;
        if (!(seconds > 0 && seconds < 86400)) throw std::runtime_error("invalid capture duration");
        std::unique_ptr<Live> live;
        if (streaming) live = std::make_unique<Live>(argv[3], argv[2], argc == 6 ? argv[5] : "");
        const int pid = FindXrService();
        if (!pid) throw std::runtime_error("no XRService");
        const int pidfd = int(syscall(SYS_pidfd_open, pid, 0));

        // Every V4L2 capture node XRService has open.
        std::vector<Cam> cams;
        const std::string dir = "/proc/" + std::to_string(pid) + "/fd";
        DIR *d = opendir(dir.c_str());
        if (!d || pidfd < 0) throw std::runtime_error("cannot access XRService cameras");
        while (dirent *e = readdir(d)) {
            char target[256] = {};
            if (readlink((dir + "/" + e->d_name).c_str(), target, sizeof target - 1) <= 0) continue;
            if (strncmp(target, "/dev/video", 10)) continue;
            Cam c;
            c.node = target + 5;
            if (live && !live->projection.Find(c.node)) continue;
            c.fd = int(syscall(SYS_pidfd_getfd, pidfd, atoi(e->d_name), 0));
            if (c.fd < 0) throw std::runtime_error(c.node + ": " + strerror(errno) + " (kernel.yama.ptrace_scope must be 0)");
            v4l2_format fmt{};
            fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            if (ioctl(c.fd, VIDIOC_G_FMT, &fmt)) { close(c.fd); continue; }
            c.width = fmt.fmt.pix_mp.width;
            c.height = fmt.fmt.pix_mp.height;
            if (!((c.width == 1056 && c.height == 1024) || (c.width == 640 && c.height == 480)) ||
                fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_GREY) { close(c.fd); continue; }
            c.stride = std::max(c.width, fmt.fmt.pix_mp.plane_fmt[0].bytesperline);
            SkipBuffered(c);
            fprintf(stderr, "%s: %ux%u stride %u\n", c.node.c_str(), c.width, c.height, c.stride);
            cams.push_back(c);
        }
        closedir(d);
        if (cams.size() != 4) throw std::runtime_error("expected four XRService GREY tracking cameras");

        SteamVr vr;
        if (!streaming && mkdir(out.c_str(), 0700)) {
            if (errno == EEXIST) throw std::runtime_error("choose a new recording directory to avoid overwriting a capture");
            throw std::runtime_error(strerror(errno));
        }
        FILE *frames = live ? nullptr : fopen((out + "/frames.csv").c_str(), "w");
        FILE *poses = live ? nullptr : fopen((out + "/poses.csv").c_str(), "w");
        if (!live && (!frames || !poses)) throw std::runtime_error("cannot write capture logs");
        if (!live) fprintf(frames, "node,seq,ts_ns,age_ns,width,height,mean,max\n");
        if (!live) fprintf(poses, "node,seq,device,valid,m00,m01,m02,m03,m10,m11,m12,m13,m20,m21,m22,m23\n");
        std::vector<uint8_t> px;
        // The V4L2 timestamps' clock: whichever puts the first frame just in the past.
        clockid_t clock = -1;
        const int64_t end = Now(CLOCK_MONOTONIC) + int64_t(seconds * 1e9);
        int64_t next_check = Now(CLOCK_MONOTONIC);
        while (live || Now(CLOCK_MONOTONIC) < end) {
            if (live && Now(CLOCK_MONOTONIC) >= next_check) {
                next_check = Now(CLOCK_MONOTONIC) + 1000000000;
                if (access(dir.c_str(), F_OK)) throw std::runtime_error("XRService exited");
            }
            for (Cam &c : cams) {
                v4l2_buffer b;
                v4l2_plane pl[VIDEO_MAX_PLANES];
                for (uint32_t i = 0; i < VIDEO_MAX_FRAME && Query(c.fd, i, b, pl); i++) {
                    if (!b.timestamp.tv_sec || (b.flags & V4L2_BUF_FLAG_QUEUED)) continue;
                    const int64_t ts = int64_t(b.timestamp.tv_sec) * 1000000000ll + b.timestamp.tv_usec * 1000ll;
                    if (ts <= c.last_ts) continue;
                    if (clock < 0) {
                        for (clockid_t k : {CLOCK_MONOTONIC_RAW, CLOCK_MONOTONIC, CLOCK_BOOTTIME, CLOCK_REALTIME}) {
                            const int64_t age = Now(k) - ts;
                            if (age >= 0 && age < 500000000) clock = k;
                            if (clock >= 0) break;
                        }
                        if (clock < 0) throw std::runtime_error("can't tell which clock the camera timestamps use");
                        fprintf(stderr, "camera clock: %s\n",
                                clock == CLOCK_MONOTONIC_RAW ? "monotonic_raw" :
                                clock == CLOCK_MONOTONIC ? "monotonic" :
                                clock == CLOCK_BOOTTIME ? "boottime" : "realtime");
                    }
                    const uint32_t seq = b.sequence;
                    const bool restarted = seq < c.top_seq;
                    if (restarted) c.top_seq = seq;
                    else if (seq > c.top_seq) c.top_seq = seq;
                    if (c.vc_supported && (!c.vc_checked || restarted || !csid_vc::WatchedHold(c.fd, c.vc_watch, c.vc_vals))) {
                        if (CheckCsidVc(c, cams)) break;
                    }
                    const int bfd = int(syscall(SYS_pidfd_getfd, pidfd, pl[0].m.fd, 0));
                    if (bfd < 0) continue;
                    const off_t size = lseek(bfd, 0, SEEK_END);
                    if (size <= 0 || uint64_t(size) < pl[0].data_offset + uint64_t(c.stride) * (c.height - 1) + c.width) {
                        close(bfd);
                        continue;
                    }
                    void *m = mmap(nullptr, size_t(size), PROT_READ, MAP_SHARED, bfd, 0);
                    close(bfd);
                    if (m == MAP_FAILED) continue;
                    // Pose at the exposure, asked for as soon as the frame is seen.
                    const int64_t age = Now(clock) - ts;
                    std::array<Pose, 16> p{};
                    const double exposure = (Now(CLOCK_MONOTONIC) - age) * 1e-9;
                    if (!live) vr.Poses(-float(age) * 1e-9f, p);
                    px.resize(size_t(c.width) * c.height);
                    const uint8_t *src = static_cast<const uint8_t *>(m) + pl[0].data_offset;
                    for (uint32_t y = 0; y < c.height; y++) memcpy(&px[size_t(y) * c.width], src + size_t(c.stride) * y, c.width);
                    munmap(m, size_t(size));
                    v4l2_buffer b2;
                    v4l2_plane pl2[VIDEO_MAX_PLANES];
                    if (!Query(c.fd, i, b2, pl2) || b2.sequence != seq || (b2.flags & V4L2_BUF_FLAG_QUEUED)) continue;  // overwritten
                    c.last_ts = ts;
                    uint64_t sum = 0;
                    int max = 0;
                    for (uint8_t v : px) sum += v, max = std::max(max, int(v));
                    if (live) {
                        double time = live->projection.Push(c.node, exposure, px, double(sum) / px.size());
                        if (time) live->Submit(vr, time);
                        continue;
                    }
                    fprintf(frames, "%s,%u,%lld,%lld,%u,%u,%.2f,%d\n", c.node.c_str(), seq, (long long)ts, (long long)age, c.width,
                            c.height, double(sum) / px.size(), max);
                    for (size_t k = 0; k < p.size(); ++k) {
                        if (!p[k].connected) continue;
                        fprintf(poses, "%s,%u,%zu,%d", c.node.c_str(), seq, k, int(p[k].valid));
                        for (float v : p[k].matrix) fprintf(poses, ",%.6f", v);
                        fprintf(poses, "\n");
                    }
                    char path[600];
                    snprintf(path, sizeof path, "%s/%s-%06u.pgm", out.c_str(), c.node.c_str(), seq);
                    FILE *f = fopen(path, "wb");
                    if (!f) throw std::runtime_error("cannot create capture image");
                    fprintf(f, "P5\n%u %u\n255\n", c.width, c.height);
                    if (fwrite(px.data(), 1, px.size(), f) != px.size() || fclose(f))
                        throw std::runtime_error("cannot write capture image");
                    c.frames++;
                }
            }
            usleep(1000);
        }
        fclose(frames);
        fclose(poses);
        for (const Cam &c : cams) fprintf(stderr, "%s: %d frames\n", c.node.c_str(), c.frames);
        return 0;
    } catch (const std::exception &e) {
        fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
