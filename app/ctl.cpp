#include "steamlink.h"
#include "common.h"
#include "modes.h"

#include <ctime>

using namespace nt;
namespace {
std::string time_string(double value) {
    const auto seconds = static_cast<std::time_t>(value);
    std::tm local{};
    localtime_r(&seconds, &local);
    std::ostringstream out;
    out << std::put_time(&local, "%H:%M:%S");
    return out.str();
}
std::string percentage(double fraction) { return std::to_string(static_cast<int>(std::nearbyint(fraction * 100))) + "%"; }
void describe(const Json& status) {
    const bool quest = status.at("owner") == "quest";
    const auto radio = status.value("radio", "");
    const std::map<std::string, std::string> radios{{"frame", "stock firmware"}, {"quest", "Pulsar host"},
        {"starting", "starting the Pulsar host"}, {"retrying", "retrying the Pulsar host"}};
    std::cout << "mode " << status.at("mode").get<std::string>() << ": Roy belongs to the "
              << (quest ? "Quest Touch Plus" : "Steam Frame") << " controllers ("
              << (radios.count(radio) ? radios.at(radio) : radio) << ")\n  "
              << status.value("reason", "") << ", " << time_string(status.value("since", 0.0)) << '\n';
    if (truth(status, "handover")) std::cout << "  waiting for SteamVR to switch the Frame controllers off\n";
    if (truth(status, "error")) std::cout << "  last radio error: " << status.value("error", "") << '\n';
    if (!truth(status, "driver_report"))
        std::cout << "  the SteamVR driver isn't reporting devices (is SteamVR running with nice_touch?)\n";
    std::cout << "Frame controllers:" << (truth(status, "watching_frame") ? "  (watching for a wake-up)" : "") << '\n';
    if (status.at("frame").empty()) std::cout << "  ?     none known yet\n";
    for (const auto& frame : status.at("frame")) {
        const bool connected = truth(frame, "connected");
        const auto side = frame.value("side", "");
        std::cout << "  " << std::left << std::setw(5) << (side.empty() ? "?" : side) << ' ' << frame.value("serial", "") << "  "
                  << (connected ? "connected" : truth(frame, "advertising") ? "advertising" : "asleep");
        const auto battery = optional<double>(frame, "battery");
        if (connected && battery) std::cout << ", battery " << percentage(*battery);
        std::cout << '\n';
    }
    std::cout << "Quest Touch Plus:\n";
    for (const auto& touch : status.at("quest")) {
        std::cout << "  " << std::left << std::setw(5) << touch.value("side", "") << ' ';
        if (!truth(touch, "paired")) {
            std::cout << "not paired\n";
            continue;
        }
        std::cout << touch.value("id", "") << "  " << (truth(touch, "connected") ? "connected" : "not connected");
        if (const auto battery = optional<int>(touch, "battery")) std::cout << ", battery " << *battery << '%';
        if (const auto firmware = optional<std::string>(touch, "firmware")) std::cout << ", firmware " << *firmware;
        if (const auto link = optional<double>(touch, "link")) std::cout << ", link " << percentage(*link);
        std::cout << '\n';
    }
    const auto pairing = status.value("pairing", Json::object());
    const auto pair_state = pairing.value("state", "off");
    if (pair_state != "off") {
        std::cout << "Pairing: " << pair_state;
        if (!pairing.value("side", Json()).is_null()) std::cout << " (" << pairing["side"].get<std::string>() << ")";
        for (const auto& side : pairing.value("paired", Json::array())) std::cout << ", paired " << side.get<std::string>();
        if (const auto left = optional<int>(pairing, "seconds_left")) std::cout << ", " << *left << " s left";
        std::cout << '\n';
    }
    const auto& events = status.at("events");
    if (!events.empty()) std::cout << "Recent:\n";
    for (size_t i = events.size() > 5 ? events.size() - 5 : 0; i < events.size(); ++i)
        std::cout << "  " << time_string(events[i].at("time")) << "  " << events[i].value("text", "") << '\n';
}
}
int main(int argc, char** argv) {
    try {
        if (argc >= 2 && std::string(argv[1]) == "steam-link-patch") {
            using namespace nt::steamlink;
            std::string op = argc == 2 ? "status" : argv[2];
            if (argc > 3 || (op != "on" && op != "off" && op != "status")) return 2;
            if (!installed()) { std::cerr << message() << '\n'; return 1; }
            if (op != "status") {
                if (!nt::steamlink::select(op == "on")) return 1;
                for (int i = 0; i < 80 && read(state) != op; ++i) usleep(100000);
            }
            std::cout << (enabled() ? "on  " : "off  ") << message() << '\n';
            return read(state) == (enabled() ? "on" : "off") ? 0 : 1;
        }
        bool json = false;
        std::vector<std::string> args;
        for (int i = 1; i < argc; ++i) {
            const std::string value = argv[i];
            if (value == "--help") {
                log("Usage: nice-touch-ctl [status [--json] | auto | frame | quest | use frame|quest | steam-link-patch [on|off|status] | steam-link [on|off] | pair [cancel|dismiss]]");
                return 0;
            }
            if (value == "--json") json = true;
            else args.push_back(value);
        }
        const auto action = args.empty() ? std::string("status") : args[0];
        if (action == "steam-link" && args.size() == 1) {
            const bool requested = fs::exists(state_dir() / "steam-link");
            std::string profile = "unknown";
            try {
                const auto report = read_json("/dev/shm/nice-touch-devices.json");
                const double age = now() - report.value("time", 0.);
                if (age >= -.01 && age < 3) profile = report.value("input_profile", "unknown");
            } catch (const std::exception&) {}
            if (json) log(Json{{"enabled", requested}, {"input_profile", profile}}.dump());
            else log(std::string("Steam Link mode ") + (requested ? "on" : "off") + ", active profile " + profile);
            return 0;
        }
        if (action == "steam-link" && args.size() == 2 && (args[1] == "on" || args[1] == "off")) {
            const auto path = state_dir() / "steam-link";
            if (args[1] == "on") {
                fs::create_directories(state_dir());
                atomic_write(path, "frame_controller\n");
            } else fs::remove(path);
            if (steamlink::read(steamlink::state) == "on")
                log("The native Touch patch takes priority until steam-link-patch off.");
            log("Steam Link mode " + args[1] + ". Restart SteamVR to apply the controller profile.");
            return 0;
        }
        Json command;
        if (action == "status" && args.size() <= 1) command = {{"cmd", "status"}};
        else if (mode_name(action) && args.size() == 1) command = {{"cmd", "mode"}, {"mode", action}};
        else if (action == "use" && args.size() == 2 && pair_name(args[1])) command = {{"cmd", "use"}, {"pair", args[1]}};
        else if (action == "pair" && args.size() <= 2)
            command = {{"cmd", "pairing"}, {"action", args.size() == 2 ? args[1] : "start"}};
        else throw std::runtime_error("invalid command; see nice-touch-ctl --help");
        const auto reply = request(command);
        require(truth(reply, "ok"), reply.value("error", "command failed"));
        if (action != "status") log("ok");
        else if (json) log(reply.at("status").dump(2));
        else if (reply.at("status").empty()) log("Nice Touch is starting");
        else describe(reply.at("status"));
        return 0;
    } catch (const std::system_error& error) {
        std::cerr << "nice-touch.service isn't answering (" << error.what() << "). Check systemctl --user status nice-touch.service\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
