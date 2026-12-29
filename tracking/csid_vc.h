// Fixes the Steam Frame kernel 7.2 CSID virtual-channel filter bug (ValveSoftware/SteamOS#3227).
//
// With the colour passthrough module attached, the FPGA multiplexes both upper tracking cameras
// onto one CSI-2 link into csid2: upper_left on VC 0, upper_right on VC 1, both RAW8 (DT 0x2a).
// Kernel 7.2 sets every RDI on csid2 to VC 0 at stream start, so /dev/video6 and /dev/video7 both
// deliver upper_left's frames. Valve's camss driver exposes private register ioctls on the video
// nodes (video group, no root), so userspace can restore VC n on any enabled RDI n that duplicates
// a lower RDI's VC and data type (matching kernel 6.18 and LHSync PR #2). Once the kernel fixes
// this, every RDI already has a distinct VC and this becomes a read-only no-op.
#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <cstring>
#include <fstream>
#include <vector>
#endif

namespace csid_vc {

constexpr int kNrdi = 4;
constexpr uint32_t kEn = 1u << 31;
constexpr unsigned kVcShift = 22;
constexpr uint32_t kVcMask = 0x1fu << kVcShift;
constexpr uint32_t kDtMask = 0x3fu << 16;

constexpr uint32_t Cfg0Offset(unsigned rdi) { return 0x500u + 0x100u * rdi; }
constexpr unsigned Vc(uint32_t cfg0) { return (cfg0 & kVcMask) >> kVcShift; }

using State = std::array<uint32_t, kNrdi>;

// True when RDI `n` is enabled and filters virtual channel `vc` and the same data type as `dt_of`.
inline bool Takes(const State &cfg0, int n, unsigned vc, uint32_t dt_of) {
    return (cfg0[n] & kEn) && Vc(cfg0[n]) == vc && (cfg0[n] & kDtMask) == (dt_of & kDtMask);
}

// Finds enabled RDIs (n >= 1) filtering the same VC and data type as an enabled lower RDI and
// assigns each VC n (unless another enabled RDI already filters VC n with that data type).
// Returns a bitmask of changed RDIs.
inline unsigned Fix(const State &cfg0, State &fixed) {
    fixed = cfg0;
    unsigned changed = 0;
    for (int n = 1; n < kNrdi; ++n) {
        if (!(fixed[n] & kEn) || Vc(fixed[n]) == unsigned(n)) continue;
        bool dup = false, taken = false;
        for (int j = 0; j < n; ++j) dup = dup || Takes(fixed, j, Vc(fixed[n]), fixed[n]);
        for (int j = 0; j < kNrdi; ++j) taken = taken || (j != n && Takes(fixed, j, unsigned(n), fixed[n]));
        if (!dup || taken) continue;
        fixed[n] = (fixed[n] & ~kVcMask) | (uint32_t(n) << kVcShift);
        changed |= 1u << n;
    }
    return changed;
}

// Limit automatic hardware writes to the observed upper-camera fault. A duplicate
// on a colour or metadata stream, or a different routing, may be intentional.
inline unsigned FixUpper(const State &cfg0, State &fixed) {
    constexpr uint32_t raw8 = 0x2au << 16;
    if (Takes(cfg0, 0, 0, raw8) && Takes(cfg0, 1, 0, raw8) && Fix(cfg0, fixed) == (1u << 1))
        return 1u << 1;
    fixed = cfg0;
    return 0;
}

// Bitmask of enabled RDIs whose reset to VC 0 (at a kernel stream restart) would make them
// duplicate a lower enabled RDI on VC 0 with the same data type.
inline unsigned Watch(const State &cfg0) {
    unsigned mask = 0;
    for (int n = 1; n < kNrdi; ++n) {
        if (!(cfg0[n] & kEn) || Vc(cfg0[n]) == 0) continue;
        for (int j = 0; j < n; ++j) {
            if (Takes(cfg0, j, 0, cfg0[n])) {
                mask |= 1u << n;
                break;
            }
        }
    }
    return mask;
}

inline std::string Describe(const State &before, const State &after, unsigned mask) {
    std::string out;
    char buf[48];
    for (int n = 0; n < kNrdi; ++n) {
        if (!(mask & (1u << n))) continue;
        snprintf(buf, sizeof buf, "%sRDI%d VC %u->%u", out.empty() ? "" : ", ", n, Vc(before[n]), Vc(after[n]));
        out += buf;
    }
    return out;
}

#ifdef __linux__

struct Reg {
    int type;  // 0: CSID register
    uint32_t offset;
    uint32_t value;
};
struct Regs {
    uint32_t count;
    Reg *regs;
};

constexpr unsigned long kPrivGRegs = _IOWR('V', BASE_VIDIOC_PRIVATE + 2, Regs);
constexpr unsigned long kPrivSRegsDelayed = _IOW('V', BASE_VIDIOC_PRIVATE + 5, Regs);

inline bool ReadAll(int fd, State &out) {
    Reg r[kNrdi];
    for (int n = 0; n < kNrdi; ++n) r[n] = {0, Cfg0Offset(unsigned(n)), 0};
    Regs q{kNrdi, r};
    if (ioctl(fd, kPrivGRegs, &q) != 0) return false;
    for (int n = 0; n < kNrdi; ++n) out[n] = r[n].value;
    return true;
}

// Fast per-frame check (~2 us): reads only the watched RDIs and checks they still hold `expected`.
inline bool WatchedHold(int fd, unsigned watch_mask, const State &expected) {
    if (!watch_mask) return true;
    Reg r[kNrdi];
    Regs q{0, r};
    for (int n = 0; n < kNrdi; ++n)
        if (watch_mask & (1u << n)) r[q.count++] = {0, Cfg0Offset(unsigned(n)), 0};
    if (ioctl(fd, kPrivGRegs, &q) != 0) return false;
    for (uint32_t j = 0, n = 0; n < uint32_t(kNrdi); ++n)
        if ((watch_mask & (1u << n)) && r[j++].value != expected[n]) return false;
    return true;
}

// Writes the RDIs in `mask` via VIDIOC_PRIV_S_REGS_DELAYED (applied at frame end).
// When `wait_readback` is true, polls up to 300 ms until the hardware reflects `want`.
inline bool WriteMask(int fd, const State &want, unsigned mask, State &after, bool wait_readback,
                      std::string *error = nullptr) {
    Reg r[kNrdi];
    Regs q{0, r};
    for (int n = 0; n < kNrdi; ++n)
        if (mask & (1u << n)) r[q.count++] = {0, Cfg0Offset(unsigned(n)), want[n]};
    if (!q.count) return false;
    if (ioctl(fd, kPrivSRegsDelayed, &q) != 0) {
        if (error) *error = std::strerror(errno);
        return false;
    }
    if (!wait_readback) {
        after = want;
        return true;
    }
    for (int t = 0; t < 60; ++t) {
        usleep(5000);
        if (!ReadAll(fd, after)) {
            if (error) *error = std::strerror(errno);
            return false;
        }
        bool done = true;
        for (int n = 0; n < kNrdi; ++n)
            if ((mask & (1u << n)) && after[n] != want[n]) done = false;
        if (done) return true;
    }
    if (error) *error = "not applied within 300 ms";
    return false;
}

// Non-blocking periodic watcher for background services (no ptrace_scope needed).
// Scans msm_vfe*_video0 nodes once, then checks each active CSID without blocking.
class Watcher {
public:
    // Checks active CSIDs and schedules a delayed write for any duplicated RDI.
    // Returns a short description once per fix cycle (avoids spamming while cameras are paused).
    std::string Poll() {
        if (!discovered_) Discover();
        std::string report;
        for (Node &node : nodes_) {
            const int fd = open(node.path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            State cur{}, want{}, after{};
            if (ReadAll(fd, cur)) {
                const unsigned m = FixUpper(cur, want);
                if (!m) {
                    node.pending = false;
                } else if (WriteMask(fd, want, m, after, false) && !node.pending) {
                    node.pending = true;
                    if (!report.empty()) report += "; ";
                    report += node.path + ": " + Describe(cur, want, m);
                }
            }
            close(fd);
        }
        return report;
    }

private:
    struct Node {
        std::string path;
        bool pending = false;
    };

    void Discover() {
        discovered_ = true;
        DIR *d = opendir("/sys/class/video4linux");
        if (!d) return;
        while (dirent *e = readdir(d)) {
            if (std::strncmp(e->d_name, "video", 5) != 0) continue;
            std::ifstream f(std::string("/sys/class/video4linux/") + e->d_name + "/name");
            std::string name;
            if (!std::getline(f, name)) continue;
            // One video0 node per VFE is enough to inspect that CSID's RDI0..3 registers.
            if (name.rfind("msm_vfe", 0) == 0 && name.size() >= 7 &&
                name.compare(name.size() - 7, 7, "_video0") == 0) {
                nodes_.push_back({std::string("/dev/") + e->d_name, false});
            }
        }
        closedir(d);
    }

    bool discovered_ = false;
    std::vector<Node> nodes_;
};

#else

class Watcher {
public:
    std::string Poll() { return {}; }
};

#endif

}  // namespace csid_vc
