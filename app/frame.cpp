#include "frame.h"

#include <regex>

namespace nt {
namespace {
const fs::path known_path = state_dir() / "frame-controllers.json";
const fs::path restore_path = state_dir() / "power-restore.json";

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
    return text;
}
std::string run_command(const std::vector<std::string>& args, double seconds) {
    char name[] = "/tmp/nice-touch-command-XXXXXX";
    Fd output(mkstemp(name));
    check(output.get(), "create command output");
    unlink(name);
    check(fcntl(output.get(), F_SETFD, FD_CLOEXEC), "set command output close-on-exec");
    Process child;
    child.start(args, -1, output.get());
    const double deadline = now() + seconds;
    std::optional<int> status;
    while (!(status = child.poll()) && now() < deadline) sleep(.025);
    require(status.has_value(), args.front() + " timed out");
    require(WIFEXITED(*status) && WEXITSTATUS(*status) == 0, args.front() + " failed");
    std::array<char, 8192> data{};
    const auto size = pread(output.get(), data.data(), data.size(), 0);
    check(size, "read command output");
    return std::string(data.data(), size);
}
std::string vrcmd(std::vector<std::string> args) {
    const std::string bin = "/opt/steamvr/bin/linuxarm64";
    args.insert(args.begin(), {"env", "LD_LIBRARY_PATH=" + bin, bin + "/vrcmd"});
    return run_command(args, 3);
}
}
KnownControllers::KnownControllers() {
    try {
        for (const auto& [serial, role] : read_json(known_path).get<std::map<std::string, std::string>>())
            roles[lower(serial)] = role;
    } catch (const std::exception&) {}
    const std::regex entry(R"(Roy dongle received pairing table entry\s+\d+\s*/\s*\d+:\s*([0-9a-f]{12})\b)");
    for (const char* file : {"vrserver.txt", "vrserver.previous.txt"}) {
        std::ifstream input(home() / ".local/share/Steam/logs" / file);
        std::string line;
        while (std::getline(input, line)) {
            std::smatch match;
            if (std::regex_search(line, match, entry)) learn(match[1]);
        }
    }
}
bool KnownControllers::learn(const std::string& serial, const std::string& role) {
    if (serial.size() != 12 || serial.find_first_not_of("0123456789abcdef") != std::string::npos
        || serial == "000000000000" || serial == "ffffffffffff") return false;
    const auto current = roles.find(serial);
    if (current != roles.end() && (role.empty() || role == current->second)) return false;
    roles[serial] = role;
    write_json(known_path, roles);
    return true;
}
std::vector<std::string> KnownControllers::targets() const {
    std::vector<std::string> selected;
    for (const std::string side : {"left", "right"}) {
        const auto it = std::find_if(roles.begin(), roles.end(), [&](const auto& entry) { return entry.second == side; });
        if (it != roles.end()) selected.push_back(it->first);
    }
    for (const auto& [serial, role] : roles) {
        if (selected.size() >= 2) break;
        if (std::find(selected.begin(), selected.end(), serial) == selected.end()) selected.push_back(serial);
    }
    return selected;
}
Address air_address(const std::string& serial) {
    auto bytes = unhex(serial);
    require(bytes.size() == 6, "invalid Frame controller address");
    if ((bytes.back() & 0xc0) != 0xc0 && (bytes.front() & 0xc0) == 0xc0) std::reverse(bytes.begin(), bytes.end());
    Address result;
    std::copy(bytes.begin(), bytes.end(), result.begin());
    return result;
}
std::optional<Json> frame_report(double time) {
    try {
        const auto report = read_json("/dev/shm/nice-touch-devices.json");
        if (time - report.value("time", 0.0) > 3) return {};
        Json controllers = Json::array();
        for (auto entry : report.value("devices", Json::array())) {
            if (entry.value("driver", "") != "cv" || entry.value("class", "") != "controller" || !truth(entry, "serial")) continue;
            entry["serial"] = lower(entry.at("serial").get<std::string>());
            controllers.push_back(std::move(entry));
        }
        return controllers;
    } catch (const std::exception&) { return {}; }
}
void MotionMonitor::poll(double time) {
    if (!pipe && time >= retry) {
        try {
            pipe.emplace();
            check(fcntl(pipe->reader.get(), F_SETFL, O_NONBLOCK), "set motion pipe nonblocking");
            helper.start({(checkout() / "build/nice-touch-vr").string(), "motion"}, -1, pipe->writer.get());
            pipe->writer.reset();
        } catch (const std::exception& error) {
            log("SteamVR motion: " + std::string(error.what()));
            pipe.reset();
            retry = time + 5;
        }
    }
    if (!pipe) return;
    char data[8192];
    for (;;) {
        const auto size = ::read(pipe->reader.get(), data, sizeof(data));
        if (size <= 0) break;
        buffer.append(data, size);
    }
    for (size_t end; (end = buffer.find('\n')) != std::string::npos;) {
        try {
            for (const auto& entry : Json::parse(buffer.substr(0, end))) {
                auto& history = samples[entry.at(0).get<int>()];
                history.push_back({time, entry.at(1).get<double>(), entry.at(2).get<double>()});
                while (time - history.front()[0] > 1) history.pop_front();
            }
            last_sample = time;
        } catch (const std::exception&) {}
        buffer.erase(0, end + 1);
    }
    if (helper.poll()) {
        pipe.reset();
        buffer.clear();
        samples.clear();
        retry = time + 5;
    }
}
std::optional<std::pair<double, double>> MotionMonitor::motion(const std::vector<int>& indices, double time) const {
    if (indices.empty() || time - last_sample > .5) return {};
    double speed = 0, spin = 0;
    for (int index : indices) {
        auto it = samples.find(index);
        if (it == samples.end() || it->second.empty() || time - it->second.back()[0] > 1) return {};
        for (const auto& sample : it->second) {
            if (time - sample[0] > 1) continue;
            if (sample[1] < 0 || sample[2] < 0) return {};
            speed = std::max(speed, sample[1]);
            spin = std::max(spin, sample[2]);
        }
    }
    return {{speed, spin}};
}
SteamVrPower::SteamVrPower() {
    try { saved = read_json(restore_path).at("restore").get<double>(); } catch (const std::exception&) {}
    changed = saved.has_value();
    worker = std::thread(&SteamVrPower::run, this);
}
SteamVrPower::~SteamVrPower() {
    {
        std::lock_guard lock(mutex);
        handover = false;
        stopping = true;
        pending.clear();
    }
    wake.notify_one();
    worker.join();
}
void SteamVrPower::begin(std::vector<int> indices) {
    std::lock_guard lock(mutex);
    ++generation;
    pending = std::move(indices);
    handover = pending.empty();
    changed = true;
    wake.notify_one();
}
void SteamVrPower::fallback() {
    std::lock_guard lock(mutex);
    handover = changed = true;
    wake.notify_one();
}
void SteamVrPower::end() {
    std::lock_guard lock(mutex);
    ++generation;
    handover = false;
    pending.clear();
    changed = true;
    wake.notify_one();
}
void SteamVrPower::run() {
    for (;;) {
        std::vector<int> indices;
        bool accelerated, stop;
        unsigned handover_generation;
        {
            std::unique_lock lock(mutex);
            wake.wait_for(lock, std::chrono::seconds(10), [&] { return changed || stopping; });
            changed = false;
            accelerated = handover;
            handover_generation = generation;
            stop = stopping;
            indices.swap(pending);
        }
        if (!indices.empty()) {
            try {
                std::vector<std::string> args{(checkout() / "build/nice-touch-vr").string(), "power-off"};
                for (int index : indices) args.push_back(std::to_string(index));
                run_command(args, 3);
                log("switched Frame controllers off directly");
            } catch (const std::exception& error) {
                log(std::string("could not switch Frame controllers off directly: ") + error.what());
                std::lock_guard lock(mutex);
                if (generation == handover_generation && !stopping) handover = accelerated = true;
            }
        }
        try { reconcile(accelerated); }
        catch (const std::exception& error) { log(std::string("SteamVR power timeout: ") + error.what()); }
        if (stop) return;
    }
}
void SteamVrPower::reconcile(bool accelerated) {
    if (!saved && !accelerated) return;
    const auto output = vrcmd({"--settings-float", "power.turnOffControllersTimeout"});
    std::smatch match;
    if (!std::regex_search(output, match, std::regex(R"(power\.turnOffControllersTimeout=([0-9.]+))"))) return;
    const double current = std::stod(match[1]);
    const double target = accelerated ? 5.0 : *saved;
    if (std::abs(current - target) >= .5) {
        if (!saved) {
            write_json(restore_path, {{"restore", current}});
            saved = current;
        }
        vrcmd({"--set-settings-float", "power.turnOffControllersTimeout", std::to_string(target)});
        log("SteamVR power.turnOffControllersTimeout: " + std::to_string(current) + " -> " + std::to_string(target));
        return;  // Keep the recovery file until the next read confirms the restore.
    }
    if (!accelerated && saved) {
        fs::remove(restore_path);
        saved.reset();
    }
}
}
