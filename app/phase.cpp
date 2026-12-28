#include "phase.h"
#include "cadence.h"

#include <linux/gpio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

namespace nt {
namespace {
constexpr int default_period = 33333;
double raw_time() {
    timespec time{};
    check(clock_gettime(CLOCK_MONOTONIC_RAW, &time), "read raw clock");
    return time.tv_sec + time.tv_nsec * 1e-9;
}
double centered(double value, double period, double half) {
    double remainder = std::fmod(value + half, period);
    if (remainder < 0) remainder += period;
    return remainder - half;
}
}
PhaseLock::PhaseLock(Host& host, int period, int delay)
    : host(host), enabled(period == 0), base_delay(delay), deadline(raw_time() + .5),
      period(period ? period : default_period), delay(delay) {}
PhaseLock::~PhaseLock() {
    if (gpio.get() >= 0) {
        try { line_set(false); } catch (const std::exception&) {}
    }
    if (exposure) munmap(const_cast<nice_touch::ExposureRing*>(exposure), sizeof(*exposure));
}
bool PhaseLock::line_ready() {
    const double time = now();
    if (time < next_check) return gpio.get() >= 0;
    next_check = time + 5;
    try {
        const auto dir = env("XDG_RUNTIME_DIR");
        if (dir.empty()) return false;
        Fd peer(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
        check(peer.get(), "create clock sync socket");
        timeout(peer.get(), .1);
        const auto addr = unix_address(fs::path(dir) / "nice-touch-time-sync");
        check(connect(peer.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), "connect clock sync socket");
        ucred credentials{};
        socklen_t length = sizeof(credentials);
        check(getsockopt(peer.get(), SOL_SOCKET, SO_PEERCRED, &credentials, &length), "read clock sync credentials");
        std::string name = contents(fs::path("/proc") / std::to_string(credentials.pid) / "comm");
        require(credentials.uid == geteuid() && name == "vrserver\n", "unexpected clock sync peer");
        char byte;
        iovec data{&byte, 1};
        alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
        msghdr message{};
        message.msg_iov = &data;
        message.msg_iovlen = 1;
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        const auto received = recvmsg(peer.get(), &message, MSG_CMSG_CLOEXEC);
        Fd handle;
        auto* header = CMSG_FIRSTHDR(&message);
        if (received >= 0 && header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS
            && header->cmsg_len == CMSG_LEN(sizeof(int))) {
            int received_fd;
            std::memcpy(&received_fd, CMSG_DATA(header), sizeof(received_fd));
            handle.reset(received_fd);
        }
        require(received == 1 && byte == 'T' && !(message.msg_flags & MSG_CTRUNC) && handle.get() >= 0,
                "invalid clock sync descriptor");
        gpio = std::move(handle);
        return true;
    } catch (const std::exception&) {
        gpio.reset();
        return false;
    }
}
void PhaseLock::line_set(bool on) {
    gpiohandle_data data{};
    data.values[0] = on;
    check(ioctl(gpio.get(), GPIOHANDLE_SET_LINE_VALUES_IOCTL, &data), "set Roy time sync GPIO");
}
void PhaseLock::sync(double time) {
    if (pending) {
        if (time - pending->before < .004) return;
        auto strobe = *pending;
        pending.reset();
        const auto words = host.link.words(mailbox + 0x70, 4);
        line_set(false);
        if (words[3] != strobe.sequence + 1) {
            ++lost;
            return;
        }
        const double beacon = 1000000 + words[0] * 2000.0 + static_cast<int32_t>(words[1]) / 64.0;
        samples.push_back({(strobe.before + strobe.after) / 2, beacon, strobe.after - strobe.before});
        while (samples.size() > 400 || time - samples.front()[0] > 20) samples.pop_front();
        refit();
        return;
    }
    if (time < next_strobe || !line_ready()) return;
    next_strobe = time + (fit ? .1 : .025);
    line_set(false);
    const auto sequence = host.link.word(mailbox + 0x7c);
    const auto before = raw_time();
    line_set(true);
    pending = Strobe{sequence, before, raw_time()};
}
void PhaseLock::refit() {
    if (samples.size() < 10) return;
    std::vector<double> widths;
    for (auto sample : samples) widths.push_back(sample[2]);
    const auto median = widths.begin() + widths.size() / 2;
    std::nth_element(widths.begin(), median, widths.end());
    const double limit = std::max(*median * 1.5, 5e-6);
    double t = 0, b = 0;
    std::vector<std::array<double, 3>> good;
    for (auto sample : samples) {
        if (sample[2] > limit) continue;
        t += sample[0];
        b += sample[1];
        good.push_back(sample);
    }
    if (good.size() < 4) return;
    t /= good.size();
    b /= good.size();
    double stt = 0, stb = 0;
    for (auto sample : good) {
        stt += (sample[0] - t) * (sample[0] - t);
        stb += (sample[0] - t) * (sample[1] - b);
    }
    if (stt <= 0) return;
    const double rate = stb / stt;
    fit = {{t, b, rate}};
    double errors = 0;
    for (auto sample : good) {
        const double error = sample[1] - (b + rate * (sample[0] - t));
        errors += error * error;
    }
    residual = std::sqrt(errors / good.size());
}
std::optional<nice_touch::ExposureEntry> PhaseLock::latest() {
    if (!exposure) {
        Fd fd(open("/dev/shm/nice-touch-exposure", O_RDONLY | O_CLOEXEC));
        struct stat info{};
        if (fd.get() < 0 || fstat(fd.get(), &info) < 0 || info.st_size < static_cast<off_t>(sizeof(*exposure))) return {};
        auto* mapped = mmap(nullptr, sizeof(*exposure), PROT_READ, MAP_SHARED, fd.get(), 0);
        if (mapped == MAP_FAILED) return {};
        exposure = static_cast<const nice_touch::ExposureRing*>(mapped);
    }
    const auto count = __atomic_load_n(&exposure->count, __ATOMIC_ACQUIRE);
    if (exposure->magic != nice_touch::kExposureMagic || !count) return {};
    return exposure->entries[(count - 1) % 64];
}
void PhaseLock::measure() {
    const auto count = __atomic_load_n(&exposure->count, __ATOMIC_ACQUIRE);
    std::vector<double> starts;
    for (uint64_t i = count - std::min<uint64_t>(count, 16); i < count; ++i) starts.push_back(exposure->entries[i % 64].start);
    const auto measured = camera_cadence(starts);
    if (!measured || (cadence && std::abs(*measured - *cadence) < 20e-6)) return;
    cadence = measured;
    period = led_period(*cadence);
    log("controller cameras run every " + std::to_string(period) + " µs");
}
bool PhaseLock::ready() {
    if (!enabled || released) return true;
    const double time = raw_time();
    const auto entry = latest();
    released = locked || time >= deadline || !entry || time - entry->received > 1;
    return released;
}
void PhaseLock::step() {
    if (!enabled) return;
    sync(raw_time());
    const double time = raw_time();
    if (time < next_update || pending) return;
    next_update = time + .1;
    const auto entry = latest();
    const bool exposing = entry && time >= entry->received && time - entry->received <= 1;
    if (exposing) measure();
    if (!fit || time - samples.back()[0] > 1 || !exposing || !cadence) {
        if (locked) log("LED phase lock lost (no exposure times or clock fit)");
        locked = false;
        return;
    }
    double center = (entry->start + entry->end) / 2;
    center += std::ceil((time - center) / *cadence) * *cadence;
    const auto [t, b, rate] = *fit;
    const double beacon = b + rate * (center - t);
    double trim = 0;
    std::ifstream input("/dev/shm/nice-touch-right-phase");
    if (!(input >> trim) || !std::isfinite(trim)) trim = 0;
    double delta = centered(delay + trim - beacon - adjustment, period, period / 2.0);
    if (released && std::abs(delta) > 100) {
        const int shift = std::nearbyint(delta);
        delay = base_delay + centered(delay - shift - base_delay, period, period / 2);
        delta -= shift;
        log("LED phase correction via pulse centre " + std::to_string(delay) + " µs");
    }
    const int target = std::nearbyint(adjustment + delta);
    if (target != adjustment || !locked) host.adjust(target);
    adjustment = target;
    if (!locked) log("LED phase locked");
    locked = true;
    if (time >= next_report) {
        next_report = time + 30;
        log("LED phase: adjust " + std::to_string(adjustment) + " µs, trim " + std::to_string(trim)
            + " µs, clock fit residual " + std::to_string(residual) + " µs, "
            + std::to_string(samples.size()) + " strobes, " + std::to_string(lost) + " lost");
    }
}
}
