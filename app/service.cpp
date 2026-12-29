#include "control.h"
#include "frame.h"
#include "pairing.h"
#include "phase.h"
#include "stream.h"
#include "wake_radio.h"
#include "../tracking/csid_vc.h"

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
const fs::path stylus_bond = state_dir() / "stylus.bond.json";
const fs::path stylus_state = "/dev/shm/nice-touch-stylus";

struct Options {
    fs::path bond = right_bond, state = right_state;
    std::optional<fs::path> secondary;
    std::string hand = "right";
    bool swd = false, roy_shared = false, custom_bond = false, custom_state = false;
    LedSettings leds;
};
Options options(int argc, char** argv) {
    Options result;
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
        if (option == "--bond") { result.bond = value(); result.custom_bond = true; }
        else if (option == "--left-bond") result.secondary = value();
        else if (option == "--state") { result.state = value(); result.custom_state = true; }
        else if (option == "--hand") result.hand = value();
        else if (option == "--swd") result.swd = true;
        else if (option == "--roy-shared") result.roy_shared = true;
        else if (option == "--led-period") result.leds.period = integer();
        else if (option == "--led-ontime") result.leds.ontime = integer();
        else if (option == "--led-delay") result.leds.delay = integer();
        else throw std::runtime_error("unknown option " + option);
    }
    require(result.hand == "left" || result.hand == "right", "--hand must be left or right");
    if (result.hand == "left" && !result.custom_state) result.state = left_state;
    if (result.secondary)
        require(result.hand == "right" && result.state != left_state,
                "--left-bond requires a right primary controller and a separate state file");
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
// Picks the bonds to host from what is paired now. Without --bond the service also runs with no bond
// at all, so the app can pair the first controller; a lone left controller is hosted on its own.
// Without a right Touch Plus, a paired stylus is the right hand for good (unless with_stylus is off).
std::optional<Options> paired(Options args, bool with_stylus) {
    if (with_stylus && !args.custom_bond && !args.secondary && !args.custom_state && args.hand == "right"
        && !fs::exists(right_bond) && fs::exists(stylus_bond)) {
        args.bond = stylus_bond;
        args.state = stylus_state;
        if (fs::exists(left_bond)) args.secondary = left_bond;
        return args;
    }
    if (!args.custom_bond && !args.secondary && !args.custom_state && args.hand == "right"
        && !fs::exists(right_bond) && fs::exists(left_bond)) {
        args.bond = left_bond;
        args.hand = "left";
        args.state = left_state;
    }
    if (!args.custom_bond && !fs::exists(args.bond)) return std::nullopt;
    if (!args.secondary && args.hand == "right" && args.bond == right_bond && args.state != left_state && fs::exists(left_bond))
        args.secondary = left_bond;
    return args;
}
fs::path bond_path(const std::string& side) { return side == "stylus" ? stylus_bond : side == "left" ? left_bond : right_bond; }

struct PairingState {
    std::string state = "off";  // off, searching, pairing, done, failed, cancelled
    std::string device = "touch";  // what this session pairs: touch (either hand) or stylus
    std::string side;           // left, right or stylus: the one being paired right now
    std::vector<std::string> paired;
    double deadline = 0, finished = 0;
    bool active() const { return state == "searching" || state == "pairing"; }
};

class Service {
    const Options requested;
    Options args;
    std::optional<Bond> bond, secondary;
    Fd lock = instance_lock();
    Modes modes{saved_mode(), now()};
    Control control;
    LocalSocket haptics{"haptics.sock", SOCK_DGRAM};
    KnownControllers known;
    SteamVrPower power;
    csid_vc::Watcher csid_vc_watcher;
    std::unique_ptr<Publisher> primary, left;
    // The MX Ink stylus swaps in for the right Touch Plus (one right hand at a time, like Quest).
    // With no right Touch Plus paired there is nothing to swap: the stylus is `bond`, publishes
    // through `primary`, and stylus_out stays empty.
    std::optional<Bond> stylus;
    std::unique_ptr<Publisher> stylus_out;
    bool stylus_primary = false;
    std::vector<ControllerStream> streams;
    std::vector<std::string> scanning;
    std::set<uint64_t> recent;
    std::string radio_error, probe_error, probe_state = "off";
    std::optional<int> period;
    std::optional<double> fallback;
    bool handover = false, pair_requested = false, pair_cancel = false;
    PairingState pairing;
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
        Json pen;
        const bool stylus_only = stylus && !stylus_out;
        for (const std::string side : {"left", "right", "stylus"}) {
            const Bond* paired = side == "stylus" ? (stylus ? &*stylus : nullptr)
                : side == args.hand && bond && !stylus_only ? &*bond
                : side == "left" && secondary ? &*secondary : nullptr;
            const auto it = std::find_if(streams.begin(), streams.end(), [&](const auto& stream) { return stream.side == side; });
            const bool live = it != streams.end() && it->connected;
            Json entry{{"side", side}, {"paired", paired != nullptr}, {"id", paired ? Json(paired->serial) : Json()},
                       {"connected", live}, {"battery", live ? nullable(it->host.input.battery) : Json()},
                       {"firmware", live ? nullable(it->firmware) : Json()},
                       {"link", live && it->quality ? Json(rounded(*it->quality)) : Json()}};
            if (side == "stylus") pen = std::move(entry);
            else quest.push_back(std::move(entry));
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
                {"pairing", {{"state", pairing.state}, {"device", pairing.device}, {"side", pairing.side.empty() ? Json() : Json(pairing.side)},
                             {"paired", pairing.paired},
                             {"seconds_left", pairing.active() ? Json(int(std::ceil(std::max(0.0, pairing.deadline - time)))) : Json()}}},
                {"frame", frame}, {"quest", quest}, {"stylus", pen}, {"events", events}};
    }
    void commands(double time) {
        for (const auto& command : control.drain()) {
            if (command["cmd"] == "mode") {
                const auto value = command["mode"].get<std::string>();
                write_json(settings_path, {{"mode", value}});
                modes.set_mode(value, time);
                log("mode set to " + value);
            } else if (command["cmd"] == "pairing") {
                const auto action = command["action"].get<std::string>();
                if (action == "start" && !pairing.active()) {
                    pair_requested = true;
                    pairing = {};
                    pairing.state = "searching";
                    pairing.device = command.value("device", "touch");
                    pairing.deadline = time + 60;
                    log("pairing requested");
                } else if (action == "cancel" && pairing.active()) {
                    pair_cancel = true;
                } else if (action == "dismiss" && !pairing.active()) {
                    pairing = {};
                }
            } else {
                const auto value = command["pair"].get<std::string>();
                modes.request(value, time);
                log("switch to " + value + " requested");
            }
        }
        if (!pairing.active() && pairing.state != "off" && time - pairing.finished >= 120) pairing = {};
    }
    void publish(double time) {
        if (time < next_status) return;
        next_status = time + .25;
        auto value = status(time);
        control.publish(value);
        try { atomic_write(runtime_dir() / "status.json", value.dump()); } catch (const std::exception&) {}
    }
    Decision tick(double time) {
        commands(time);
        if (time >= next_report) {
            next_report = time + .5;
            if (const auto fixed = csid_vc_watcher.Poll(); !fixed.empty()) log("fixed CSID VC filter (" + fixed + ")");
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
        publish(time);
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
        const bool use_stylus = stylus_primary && stylus;
        Host host(link, use_stylus ? *stylus : *bond, secondary);
        host.stylus = use_stylus;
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
        // One right hand at a time: whichever of the right Touch Plus and the stylus isn't hosted
        // reads disconnected, so SteamVR never sees two right hands.
        if (stylus_out) (use_stylus ? primary : stylus_out)->disconnect();
        streams.emplace_back(host, use_stylus && stylus_out ? *stylus_out : *primary, args.leds, use_stylus ? "stylus" : args.hand);
        if (host.second && left) streams.emplace_back(*host.second, *left, args.leds, "left");
        struct Clear {
            Service& service;
            ~Clear() {
                service.recent.clear();
                for (const auto& stream : service.streams)
                    if (stream.connected) service.recent.insert(stream.host.bond.id);
                service.streams.clear();
                service.scanning.clear();
                service.primary->disconnect();
                if (service.left) service.left->disconnect();
                if (service.stylus_out) service.stylus_out->disconnect();
            }
        } clear{*this};
        PhaseLock phase(host, args.leds.period, args.leds.delay);
        double next_scan = now() + .25, next_summary = now() + 60, next_swap = now();
        const double started = now();
        while (!stopping) {
            const double time = now();
            phase.step();
            const bool accept = phase.ready();
            for (auto& stream : streams)
                if (auto frame = stream.host.poll(accept)) stream.update(*frame, phase.period, phase.delay);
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
            if (stylus_out && time >= next_swap && time - started >= 3) {
                next_swap = time + .1;
                // Like Quest: the stylus holds the right-hand slot whenever it's awake, and the right
                // Touch Plus takes it back once the stylus sleeps. An unhosted MX Ink knocks every ~2 s
                // while awake (moving or not) and goes silent when asleep; a hosted one never knocks.
                auto knocking = [&](uint64_t id) {
                    const auto it = host.heard.find(id);
                    return it != host.heard.end() && time - it->second < 2.5;
                };
                std::string reason;
                // Hysteresis: a stylus knock or two can come from one that won't finish connecting
                // (e.g. after it was dropped from the link), and a stylus that rejoins can take 8-11 s.
                // Without it the slot flipped every ~4 s, restarting the session and dropping both hands.
                if (!use_stylus && knocking(stylus->id) && host.knocks[stylus->id] >= 2)
                    reason = "MX Ink stylus is awake";
                else if (use_stylus && time - started >= 12 && !streams[0].connected && !knocking(stylus->id)
                         && knocking(bond->id))
                    reason = "MX Ink stylus is asleep";
                if (!reason.empty()) {
                    stylus_primary = !use_stylus;
                    log(reason + ": " + (stylus_primary ? "it" : "the right Touch Plus") + " takes the right-hand slot");
                    return;
                }
            }
            if (!tick(time).quest || pair_requested) {
                log("handing Roy to " + (pair_requested ? std::string("pairing") : "the Frame controllers: " + modes.reason));
                // An awake MX Ink knocks every ~2 s whether it's held or not, so while it stays awake the
                // wake probe can't tell it from a pick-up. Put it in standby (register 0x06 = 1: dark, no
                // data) and then drop it from the link (0x05), so a stylus that's put down goes silent. It
                // still wakes on motion or a button. Wait for Roy to send each before Roy is reset.
                if (use_stylus && !pair_requested && streams[0].connected) {
                    bool sent = true;
                    for (const auto& [reg, data] : {std::pair<uint8_t, Bytes>{0x06, {1}}, {0x05, {}}}) {
                        host.send_register(reg, data);
                        const double deadline = now() + .5;
                        while (host.downlink_busy() && now() < deadline) sleep(.005);
                        sent = sent && !host.downlink_busy();
                        if (reg == 0x06) sleep(1);  // as tested: let standby settle before dropping the link
                    }
                    log(sent ? "put the MX Ink stylus to sleep" : "could not put the MX Ink stylus to sleep");
                }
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
        WakeRadio radio(*bond);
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
        // The MX Ink knocks every ~2 s whenever it's awake, moving or not, and goes silent when it
        // sleeps, so TouchWake's pick-up pattern (gaps of 0.8-1.6 s) never fits it. Its wake is a run
        // of knocks after at least 4 s of listening without one; wake.clock only advances while the
        // probe listens, so paused time isn't mistaken for silence.
        double pen_last = wake.clock;
        int pen_run = 0;
        while (!stopping) {
            sleep(.1);
            const double time = now();
            if (!tick(time).probe || pair_requested) return;
            motion.poll(time);
            const auto frame_motion = motion.motion(indices(), time);
            if (!frame_motion || !resting(*frame_motion)) resting_since = -1;
            else if (resting_since < 0) resting_since = time;
            const double rested = resting_since < 0 ? 0 : time - resting_since;
            period = probe_period(frame_motion, motion.motion({0}, time), rested);
            const bool quick = period == resting_period && time - modes.since >= 15;
            const auto response = radio.poll(period, reload);
            if (stopping) return;
            reload = false;
            probe_error.clear();
            probe_state = period ? "listening" : "paused";
            if (period) wake.clock += time - last;
            last = time;
            if (response.packet) {
                const uint64_t id = response.controller.value_or(0);
                const bool pen = stylus && id == stylus->id;
                const std::string side = id == bond->id || pen ? args.hand : secondary && id == secondary->id ? "left" : "";
                bool woke = false;
                if (pen) {
                    const double gap = wake.clock - pen_last;
                    if (gap >= 4) pen_run = 1;
                    else if (pen_run && gap >= 1.5) ++pen_run;  // ignore the 0.1 s repeat in each knock
                    pen_last = wake.clock;
                    woke = pen_run >= 2;
                } else {
                    woke = !side.empty() && wake.heard(id, quick);
                }
                // The stylus wakes into the right-hand slot; the right Touch Plus takes it back.
                if (woke && side == args.hand) stylus_primary = pen;
                heard_log << std::fixed << std::setprecision(2) << time << " clock " << wake.clock << ' '
                          << (pen ? "stylus" : side.empty() ? hex(id, 16) : side) << " period " << period.value_or(0)
                          << " quick " << quick << " armed " << (pen ? pen_run > 0 : !side.empty() && wake.armed(id))
                          << (woke ? " WAKE" : "") << std::endl;
                if (woke) {
                    log((pen ? std::string("MX Ink stylus") : side + " Touch Plus") + " picked up ("
                        + (pen ? std::string("knocking after a silence") : wake.describe(id))
                        + "): switching to the Quest controllers");
                    modes.touch_woke(side, time);
                }
            }
            const auto count = response.cycles;
            if (cycles != count) {
                cycles = count;
                cycles_at = now(); // after poll: a first start reads Roy's whole flash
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
    bool load_selected(const Options& selected) {
        try {
            auto first = load_bond(selected.bond);
            auto second = selected.secondary ? std::optional<Bond>(load_bond(*selected.secondary)) : std::nullopt;
            require(!second || (second->host == first.host && second->network == first.network && second->id != first.id),
                    "dual controllers require distinct IDs on the same Pulsar network");
            args = selected;
            bond = std::move(first);
            secondary = std::move(second);
            return true;
        } catch (const std::exception& error) {
            if (requested.custom_bond || requested.secondary) throw;
            log("cannot use the saved pairing: " + std::string(error.what()));
            return false;
        }
    }
    void load_bonds() {
        primary.reset();
        left.reset();
        stylus_out.reset();
        bond.reset();
        secondary.reset();
        stylus.reset();
        stylus_primary = false;
        args = requested;
        modes.quest_paired = false;
        // An unusable stylus pairing mustn't take the left Touch Plus down with it: try again without.
        for (const bool with_stylus : {true, false}) {
            const auto selected = paired(requested, with_stylus);
            if (!selected) {
                log("no Touch Plus paired yet");
                return;
            }
            if (load_selected(*selected)) break;
            if (!with_stylus || selected->bond != stylus_bond) return;
        }
        primary = std::make_unique<Publisher>(args.state, args.hand == "right", args.roy_shared);
        if (secondary) left = std::make_unique<Publisher>(left_state, 0, args.roy_shared);
        recent.insert(bond->id);
        if (secondary) recent.insert(secondary->id);
        if (args.bond == stylus_bond) {
            stylus = bond;
            stylus_primary = true;
        } else if (args.hand == "right" && fs::exists(stylus_bond)) {
            try {
                auto pen = load_bond(stylus_bond);
                require(pen.host == bond->host && pen.network == bond->network && pen.id != bond->id
                            && (!secondary || pen.id != secondary->id),
                        "the stylus is on a different Pulsar network; pair it again");
                stylus = std::move(pen);
                stylus_out = std::make_unique<Publisher>(stylus_state, 1, args.roy_shared);
                recent.insert(stylus->id);
            } catch (const std::exception& error) {
                log("cannot use the stylus pairing: " + std::string(error.what()));
            }
        }
        modes.quest_paired = true;
        if (stylus_primary) log(std::string("hosting the MX Ink stylus") + (secondary ? " and left Touch Plus" : ""));
        else log("hosting the " + args.hand + (secondary ? " and left" : "") + " Touch Plus"
            + (stylus ? "; the MX Ink stylus swaps in for the right one" : ""));
    }
    // While pairing, the Frame controllers are off the radio, so their state says nothing about switching.
    void pairing_tick() {
        const double time = now();
        commands(time);
        publish(time);
    }
    bool pair_one(Pairing& radio, const Advert& advert) {
        const auto side = pairing.device == "stylus" ? "stylus" : advert.side();
        pairing.state = "pairing";
        pairing.side = side;
        next_status = 0;
        pairing_tick();
        const auto target = bond_path(side);
        const auto staged = state_dir() / ("." + target.filename().string() + ".pairing");
        const std::string device = side == "stylus" ? "MX Ink" : side + " Touch Plus";
        try {
            fs::create_directories(state_dir());
            fs::permissions(state_dir(), fs::perms::owner_all, fs::perm_options::replace);
            fs::remove(staged);
            std::optional<Bond> share;
            // Everything Roy hosts has to be on one Pulsar network, so join whichever pairing exists.
            for (const std::string other : {"right", "left", "stylus"}) {
                if (share || other == side || !fs::exists(bond_path(other))) continue;
                try { share = load_bond(bond_path(other)); } catch (const std::exception& error) {
                    log("pairing: not sharing the " + other + " pairing: " + error.what());
                }
            }
            radio.connect(advert.id, 15);
            radio.bond(advert.id, staged, share);
            fs::rename(staged, target);
            pairing.paired.push_back(side);
            log("pairing: " + device + " " + hex(advert.id, 16) + " type " + hex(advert.type, 8) + " paired");
            return true;
        } catch (const std::exception& error) {
            std::error_code ignored;
            fs::remove(staged, ignored);
            if (stopping || pair_cancel) throw;
            log("pairing: " + device + " " + hex(advert.id, 16) + " type " + hex(advert.type, 8) + " failed: " + error.what());
            return false;
        }
    }
    void pair_session() {
        pair_requested = false;
        if (handover) {
            handover = false;
            fallback.reset();
            power.end();
        }
        modes.handover_since.reset();
        primary.reset();
        left.reset();
        const bool pen = pairing.device == "stylus";
        log(std::string("pairing: listening for ") + (pen ? "an MX Ink" : "a Touch Plus") + " in pairing mode");
        try {
            Pairing radio([this] { pairing_tick(); return stopping || pair_cancel; });
            radio.discover();
            std::set<uint64_t> known_ids;
            std::map<uint64_t, int> attempts;
            std::set<uint64_t> heard;
            for (const auto& side : {"left", "right"}) {
                try { if (fs::exists(bond_path(side))) known_ids.insert(load_bond(bond_path(side)).id); }
                catch (const std::exception&) {}
            }
            // Not from the file: a stylus left on another network isn't in use and has to pair again.
            if (stylus) known_ids.insert(stylus->id);
            while (!stopping && !pair_cancel && now() < pairing.deadline) {
                pairing_tick();
                std::optional<Advert> found;
                for (const auto& advert : radio.adverts()) {
                    if (heard.insert(advert.id).second)
                        log("pairing: heard " + hex(advert.id, 16) + " type " + hex(advert.type, 8));
                    // The user says which kind is pairing; a Touch Plus never pairs as the stylus.
                    const bool done = pen ? advert.touch_plus()
                        : std::find(pairing.paired.begin(), pairing.paired.end(), advert.side()) != pairing.paired.end();
                    if (!found && !done && !known_ids.count(advert.id) && attempts[advert.id] < 3) found = advert;
                }
                if (found) {
                    ++attempts[found->id];
                    if (pair_one(radio, *found)) {
                        known_ids.insert(found->id);
                        // Leave time to put the other controller into pairing mode.
                        pairing.deadline = std::max(pairing.deadline, now() + 20);
                    }
                    if (pairing.paired.size() == (pen ? 1 : 2)) break;
                    pairing.state = "searching";
                    pairing.side.clear();
                    radio.discover();
                }
                sleep(.2);
            }
        } catch (const std::exception& error) {
            if (!stopping && !pair_cancel) log("pairing stopped: " + std::string(error.what()));
        }
        pairing.state = !pairing.paired.empty() ? "done" : pair_cancel || stopping ? "cancelled" : "failed";
        log("pairing " + pairing.state);
        pairing.side.clear();
        pairing.finished = now();
        pair_cancel = false;
        load_bonds();
        if (pen && stylus && !pairing.paired.empty()) stylus_primary = true;  // it's in hand: host it first
        modes.hold(now() + 15);
        // The controllers just paired are in hand, and a freshly paired Touch Plus barely answers the wake
        // probe, so switch to them now rather than wait for a wake-up.
        if (!pairing.paired.empty() && modes.mode != "frame") modes.request("quest", now());
        next_status = 0;
    }
public:
    explicit Service(Options options) : requested(std::move(options)), args(requested) {
        for (const auto& [serial, role] : known.roles) modes.frames[serial].role = role;
        load_bonds();
    }
    void run() {
        while (!stopping) {
            const auto time = now();
            const auto decision = tick(time);
            if (pair_requested) {
                pair_session();
                retry_radio = retry_probe = 0;
            } else if (decision.quest && time >= retry_radio) {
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
