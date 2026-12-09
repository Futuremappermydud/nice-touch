#include "control.h"
#include "frame.h"
#include "phase.h"
#include "stream.h"
#include "wake_radio.h"

#include <sys/file.h>

namespace nt {
namespace {
volatile std::sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }
const fs::path settings_path = home() / ".config/nice-touch/settings.json";
const fs::path right_bond = state_dir() / "right-touch-plus.bond.json";
const fs::path left_bond = state_dir() / "left-touch-plus.bond.json";
const fs::path right_state = "/dev/shm/nice-touch-right";
const fs::path left_state = "/dev/shm/nice-touch-left";

struct Options {
    fs::path bond = right_bond, state = right_state;
    std::optional<fs::path> secondary;
    std::string hand = "right";
    bool swd = false, roy_shared = false;
    LedSettings leds;
};
Options options(int argc, char** argv) {
    Options result;
    bool custom_state = false;
    for (int i = 1; i < argc; ++i) {
        const std::string option = argv[i];
        auto value = [&]() -> std::string {
            require(++i < argc, "missing value for " + option);
            return argv[i];
        };
        auto integer = [&] {
            auto argument = value();
            size_t end;
            const auto number = std::stoi(argument, &end);
            require(end == argument.size(), "expected an integer for " + option);
            return number;
        };
        if (option == "--bond") result.bond = value();
        else if (option == "--left-bond") result.secondary = value();
        else if (option == "--state") { result.state = value(); custom_state = true; }
        else if (option == "--hand") result.hand = value();
        else if (option == "--swd") result.swd = true;
        else if (option == "--roy-shared") result.roy_shared = true;
        else if (option == "--led-period") result.leds.period = integer();
        else if (option == "--led-ontime") result.leds.ontime = integer();
        else if (option == "--led-delay") result.leds.delay = integer();
        else throw std::runtime_error("unknown option " + option);
    }
    require(result.hand == "left" || result.hand == "right", "--hand must be left or right");
    if (result.hand == "left" && !custom_state) result.state = left_state;
    if (result.secondary)
        require(result.hand == "right" && result.state != left_state,
                "--left-bond requires a right primary controller and a separate state file");
    else if (result.hand == "right" && result.bond == right_bond && result.state != left_state && fs::exists(left_bond))
        result.secondary = left_bond;
    result.leds.validate();
    return result;
}
std::string saved_mode() {
    try {
        const auto mode = read_json(settings_path).at("mode").get<std::string>();
        if (mode_name(mode)) return mode;
    } catch (const std::exception&) {}
    return "auto";
}
Fd instance_lock() {
    fs::create_directories(runtime_dir());
    Fd fd(open((runtime_dir() / "service.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600));
    check(fd.get(), "open service lock");
    check(flock(fd.get(), LOCK_EX | LOCK_NB), "another Nice Touch service is running");
    return fd;
}
double rounded(double value) { return std::nearbyint(value * 1000) / 1000; }

class Service {
    Options args;
    Bond bond;
    std::optional<Bond> secondary;
    Fd lock = instance_lock();
    Modes modes{saved_mode(), now()};
    Control control;
    LocalSocket haptics{"haptics.sock", SOCK_DGRAM};
    KnownControllers known;
    SteamVrPower power;
    Publisher primary;
    std::unique_ptr<Publisher> left;
    std::vector<ControllerStream> streams;
    std::vector<std::string> scanning;
    std::set<uint64_t> recent;
    std::string radio_error, probe_error, probe_state = "off";
    std::optional<int> period;
    std::optional<double> fallback;
    bool handover = false;
    double next_report = 0, next_status = 0, retry_radio = 0, retry_probe = 0;
    double wall_base = wall() - now();

    std::vector<int> indices() const {
        std::vector<int> result;
        for (const auto& [serial, frame] : modes.frames)
            if (frame.connected && frame.index) result.push_back(*frame.index);
        return result;
    }
    Json status(double time) const {
        Json quest = Json::array(), frame = Json::array(), events = Json::array();
        for (const std::string side : {"left", "right"}) {
            const Bond* paired = side == args.hand ? &bond : side == "left" && secondary ? &*secondary : nullptr;
            const auto it = std::find_if(streams.begin(), streams.end(), [&](const auto& stream) { return stream.side == side; });
            const bool live = it != streams.end() && it->connected;
            quest.push_back({{"side", side}, {"paired", paired != nullptr}, {"id", paired ? Json(paired->serial) : Json()},
                             {"connected", live}, {"battery", live ? nullable(it->host.input.battery) : Json()},
                             {"link", live && it->quality ? Json(rounded(*it->quality)) : Json()}});
        }
        auto add_frame = [&](const std::string& serial, const FrameController& value) {
            frame.push_back({{"serial", serial}, {"side", value.role}, {"connected", value.connected && modes.owner == "frame"},
                             {"battery", nullable(value.battery)}, {"charging", value.charging},
                             {"advertising", modes.owner == "quest" && time - value.last_advert < 1 && value.adverts > 0},
                             {"watched", std::find(scanning.begin(), scanning.end(), serial) != scanning.end()}});
        };
        for (const std::string& side : {std::string("left"), std::string("right")})
            for (const auto& [serial, value] : modes.frames)
                if (value.role == side) add_frame(serial, value);
        for (const auto& [serial, value] : modes.frames)
            if (value.role != "left" && value.role != "right") add_frame(serial, value);
        for (size_t i = modes.events.size() > 8 ? modes.events.size() - 8 : 0; i < modes.events.size(); ++i) {
            const auto& [at, message] = modes.events[i];
            events.push_back({{"time", rounded(wall_base + at)}, {"text", message}});
        }
        const auto radio = modes.owner == "frame" ? "frame" : !streams.empty() ? "quest" : radio_error.empty() ? "starting" : "retrying";
        return {{"version", 1}, {"time", rounded(wall())}, {"mode", modes.mode}, {"owner", modes.owner}, {"radio", radio},
                {"handover", modes.handover_since.has_value()}, {"reason", modes.reason}, {"since", rounded(wall_base + modes.since)},
                {"error", radio_error}, {"driver_report", modes.frame_report_ok},
                {"watching_frame", !scanning.empty() && modes.mode == "auto"},
                {"watching_quest", modes.owner == "frame" && modes.mode == "auto" ? probe_state : "off"},
                {"probe_period_ms", period ? Json(*period / 1000) : Json()}, {"probe_error", probe_error},
                {"frame", frame}, {"quest", quest}, {"events", events}};
    }
    Decision tick(double time) {
        for (const auto& command : control.drain()) {
            if (command["cmd"] == "mode") {
                const auto value = command["mode"].get<std::string>();
                write_json(settings_path, {{"mode", value}});
                modes.set_mode(value, time);
                log("mode set to " + value);
            } else {
                const auto value = command["pair"].get<std::string>();
                modes.request(value, time);
                log("switch to " + value + " requested");
            }
        }
        if (time >= next_report) {
            next_report = time + .5;
            auto report = frame_report(time);
            if (report) {
                for (const auto& entry : *report) {
                    const auto serial = entry.at("serial").get<std::string>();
                    const auto role = optional<std::string>(entry, "role").value_or("");
                    if (known.learn(serial, role)) log("learned Frame controller " + serial);
                }
            }
            modes.report(report, time);
        }
        const auto decision = modes.decide(time);
        if (handover != decision.handover) {
            handover = decision.handover;
            if (handover) {
                auto devices = indices();
                if (!devices.empty()) fallback = time + 3;
                power.begin(std::move(devices));
                log(modes.reason + ": switching the Frame controllers off");
            } else {
                fallback.reset();
                power.end();
            }
        } else if (fallback && time >= *fallback) {
            fallback.reset();
            power.fallback();
        }
        if (time >= next_status) {
            next_status = time + .25;
            auto value = status(time);
            control.publish(value);
            try { atomic_write(runtime_dir() / "status.json", value.dump()); } catch (const std::exception&) {}
        }
        return decision;
    }
    void receive_haptics() {
        for (int i = 0; i < 32; ++i) {
            nice_touch::HapticEvent event{};
            const auto size = recv(haptics.socket.get(), &event, sizeof(event), MSG_TRUNC);
            if (size < 0) return;
            const double age = now() - event.issued;
            if (size != sizeof(event) || !(age >= 0 && age <= .1) ||
                !std::isfinite(event.duration) || !std::isfinite(event.amplitude)) continue;
            for (auto& stream : streams)
                if (stream.connected && stream.host.bond.id == event.serial)
                    stream.vibrate(event.issued, event.duration, event.amplitude);
        }
    }
    void quest_session() {
        RadioLock radio_lock;
        RoyLink link;
        Host host(link, bond, secondary);
        struct Reset {
            RoyLink& link;
            ~Reset() { link.reset(); }
        } reset{link};
        const auto targets = known.targets();
        std::vector<Address> addresses;
        for (const auto& target : targets) addresses.push_back(air_address(target));
        host.start(!args.swd, addresses);
        modes.quest_started(now());
        radio_error.clear();
        scanning = targets;
        streams.reserve(2);
        streams.emplace_back(host, primary, args.leds, args.hand);
        if (host.second && left) streams.emplace_back(*host.second, *left, args.leds, "left");
        struct Clear {
            Service& service;
            ~Clear() {
                service.recent.clear();
                for (const auto& stream : service.streams)
                    if (stream.connected) service.recent.insert(stream.host.bond.id);
                service.streams.clear();
                service.scanning.clear();
                service.primary.disconnect();
                if (service.left) service.left->disconnect();
            }
        } clear{*this};
        PhaseLock phase(host, args.leds.period, args.leds.delay);
        double next_scan = now() + .25, next_summary = now() + 60;
        while (!stopping) {
            const double time = now();
            phase.step();
            const bool accept = phase.ready();
            for (auto& stream : streams)
                if (auto frame = stream.host.poll(accept)) stream.update(*frame, phase.delay);
            if (!targets.empty() && time >= next_scan) {
                next_scan = time + .25;
                const auto stats = link.bytes(ble_scan + 4, 24 * targets.size());
                std::vector<std::pair<std::string, uint32_t>> counts;
                for (size_t i = 0; i < targets.size(); ++i)
                    counts.emplace_back(targets[i], read<uint32_t>(stats, i * 24 + 8) + read<uint32_t>(stats, i * 24 + 12));
                modes.adverts(counts, time);
            }
            if (time >= next_summary) {
                next_summary += 60;
                for (const auto& stream : streams) log(stream.side + ": " + stream.host.summary());
            }
            if (!tick(time).quest) {
                log("handing Roy to the Frame controllers: " + modes.reason);
                return;
            }
            receive_haptics();
            if (streams.size() == 2 && streams[1].buffered_until < streams[0].buffered_until) {
                if (!streams[1].haptics(now())) streams[0].haptics(now());
            } else if (!streams[0].haptics(now()) && streams.size() == 2) {
                streams[1].haptics(now());
            }
            sleep(time + .004 - now());
        }
    }
    void wake_session() {
        WakeRadio radio(bond);
        MotionMonitor motion;
        TouchWake wake(recent);
        std::ofstream heard_log("/dev/shm/nice-touch-probe.log");
        heard_log << "# probe start; recently connected:";
        for (auto id : recent) heard_log << ' ' << hex(id, 16);
        heard_log << std::endl;
        std::deque<double> restarts;
        double resting_since = -1;
        int64_t cycles = -1;
        bool reload = false;
        double last = now(), cycles_at = last;
        while (!stopping) {
            sleep(.1);
            const double time = now();
            if (!tick(time).probe) return;
            motion.poll(time);
            period = probe_period(motion.motion(indices(), time));
            if (period != resting_period) resting_since = -1;
            else if (resting_since < 0) resting_since = time;
            const bool quick = resting_since >= 0 && time - resting_since >= 2 && time - modes.since >= 15;
            const auto response = radio.poll(period, reload);
            if (stopping) return;
            reload = false;
            probe_error.clear();
            probe_state = period ? "listening" : "paused";
            if (period) wake.clock += time - last;
            last = time;
            if (response.packet) {
                const uint64_t id = response.controller.value_or(0);
                const std::string side = id == bond.id ? args.hand : secondary && id == secondary->id ? "left" : "";
                const bool woke = !side.empty() && wake.heard(id, quick);
                heard_log << std::fixed << std::setprecision(2) << time << " clock " << wake.clock << ' '
                          << (side.empty() ? hex(id, 16) : side) << " period " << period.value_or(0)
                          << " quick " << quick << " armed " << (!side.empty() && wake.armed(id))
                          << (woke ? " WAKE" : "") << std::endl;
                if (woke) {
                    log(side + " Touch Plus picked up (" + wake.describe(id) + "): switching to the Quest controllers");
                    modes.touch_woke(side, time);
                }
            }
            const auto count = response.cycles;
            if (cycles != count) {
                cycles = count;
                cycles_at = time;
            } else if (time - cycles_at > (period ? 1.5 : 3)) {
                while (!restarts.empty() && time - restarts.front() >= 60) restarts.pop_front();
                restarts.push_back(time);
                require(restarts.size() <= 3, "the wake probe keeps stalling");
                log("wake probe stalled; reloading it");
                reload = true;
                cycles = -1;
            }
        }
    }
public:
    explicit Service(Options options)
        : args(std::move(options)), bond(load_bond(args.bond)),
          secondary(args.secondary ? std::optional<Bond>(load_bond(*args.secondary)) : std::nullopt),
          primary(args.state, args.hand == "right", args.roy_shared) {
        require(!secondary || (secondary->host == bond.host && secondary->network == bond.network && secondary->id != bond.id),
                "dual controllers require distinct IDs on the same Pulsar network");
        for (const auto& [serial, role] : known.roles) modes.frames[serial].role = role;
        recent.insert(bond.id);
        if (secondary) {
            recent.insert(secondary->id);
            left = std::make_unique<Publisher>(left_state, 0, args.roy_shared);
        }
    }
    void run() {
        while (!stopping) {
            const auto time = now();
            const auto decision = tick(time);
            if (decision.quest && time >= retry_radio) {
                try { quest_session(); }
                catch (const std::exception& error) {
                    radio_error = error.what();
                    log("Roy session ended: " + radio_error);
                    retry_radio = now() + 3;
                }
            } else if (decision.probe && time >= retry_probe) {
                try {
                    wake_session();
                    probe_error.clear();
                    probe_state = "off";
                } catch (const std::exception& error) {
                    probe_error = error.what();
                    probe_state = "error";
                    log("Touch Plus wake probe stopped: " + probe_error);
                    retry_probe = now() + 30;
                }
                period.reset();
            } else {
                sleep(.1);
            }
        }
    }
};
}
}
int main(int argc, char** argv) {
    using namespace nt;
    if (argc == 2 && std::string(argv[1]) == "--help") {
        log("Usage: nice-touch-service [--bond PATH] [--left-bond PATH] [--state PATH] [--hand left|right]\n"
            "                          [--swd] [--roy-shared] [--led-period US] [--led-ontime US] [--led-delay US]");
        return 0;
    }
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    std::signal(SIGPIPE, SIG_IGN);
    try {
        Service service(options(argc, argv));
        service.run();
        log("stopping; Roy returns to its stock firmware");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
