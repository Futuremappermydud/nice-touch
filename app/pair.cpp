#include "pairing.h"

#include <set>

using namespace nt;

namespace {
volatile std::sig_atomic_t interrupted = 0;
void stop(int) { interrupted = 1; }
double seconds_option(const char* text, double limit) {
    size_t end;
    const double seconds = std::stod(text, &end);
    require(end == std::strlen(text) && seconds > 0 && seconds <= limit,
            "time must be greater than zero and at most " + std::to_string(int(limit)) + " seconds");
    return seconds;
}
}

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--help") {
            log("Usage: nice-touch-pair --scan SECONDS\n"
                "       nice-touch-pair CONTROLLER_ID (--bond NEW_PATH | --probe) [--share-host PATH] [--timeout SECONDS]");
            return 0;
        }
        std::signal(SIGTERM, stop);
        std::signal(SIGINT, stop);
        if (argc == 3 && std::string(argv[1]) == "--scan") {
            const double deadline = now() + seconds_option(argv[2], 90);
            Pairing radio([] { return bool(interrupted); });
            radio.discover();
            log("Listening for controllers in pairing mode");
            std::set<uint64_t> seen;
            while (!interrupted && now() < deadline) {
                for (const auto& advert : radio.adverts())
                    if (seen.insert(advert.id).second)
                        std::cout << hex(advert.id, 16) << ' '
                                  << (advert.touch_plus() ? advert.side() : "not a known Touch Plus,") << " type " << hex(advert.type, 8) << std::endl;
                sleep(.2);
            }
            return 0;
        }
        require(argc >= 2, "specify a controller ID in hex");
        std::string id = argv[1];
        if (id.rfind("0x", 0) == 0 || id.rfind("0X", 0) == 0) id.erase(0, 2);
        require(!id.empty() && id.size() <= 16 && id.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos,
                "expected a 64-bit controller ID in hex");
        const auto controller = std::stoull(id, nullptr, 16);
        require(static_cast<uint32_t>(controller) != 0, "controller ID must have a nonzero radio address");
        std::optional<fs::path> path, share_path;
        bool probe = false;
        double seconds = 15;
        for (int i = 2; i < argc; ++i) {
            const std::string option = argv[i];
            if (option == "--probe") { probe = true; continue; }
            require(++i < argc, "missing value for " + option);
            if (option == "--bond") path = argv[i];
            else if (option == "--share-host") share_path = argv[i];
            else if (option == "--timeout") seconds = seconds_option(argv[i], 90);
            else throw std::runtime_error("unknown option " + option);
        }
        require(probe != path.has_value(), "specify either --probe or --bond");
        require(!path || !fs::exists(*path), "the bond path already exists");
        const auto share = share_path ? std::optional<Bond>(load_bond(*share_path)) : std::nullopt;
        require(!share || share->id != controller, "select a different controller to share the host");
        Pairing radio([] { return bool(interrupted); });
        radio.connect(controller, seconds);
        log("Roy received a DMM reply from the selected controller");
        if (path) {
            radio.bond(controller, *path, share);
            log("Controller accepted secure pairing. Bond saved to " + path->string());
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
