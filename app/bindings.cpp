#include "common.h"

using namespace nt;
int main(int argc, char** argv) {
    try {
        require(argc == 3, "Usage: nice-touch-bindings SOURCE OUTPUT");
        auto bindings = read_json(argv[1]);
        auto& system = bindings.at("bindings").at("/actions/system");
        auto chords = system.value("chords", Json::array());
        auto sources = system.at("sources");
        const auto remove_chord = [](const Json& chord) {
            auto output = chord.at("output").get<std::string>();
            std::transform(output.begin(), output.end(), output.begin(), [](unsigned char c) { return std::tolower(c); });
            return output == "/actions/system/in/takescreenshot";
        };
        chords.erase(std::remove_if(chords.begin(), chords.end(), remove_chord), chords.end());
        const auto remove_source = [](const Json& source) {
            const auto path = source.at("path").get<std::string>();
            for (const std::string side : {"left", "right"})
                for (const std::string control : {"system", "trigger"})
                    if (path == "/user/hand/" + side + "/input/" + control) return true;
            return false;
        };
        sources.erase(std::remove_if(sources.begin(), sources.end(), remove_source), sources.end());
        for (const std::string side : {"left", "right"}) {
            for (const auto& [control, action] : {std::pair{"dashboard", "ToggleDashboard"}, {"screenshot", "TakeScreenshot"}}) {
                sources.push_back({{"inputs", {{"click", {{"output", std::string("/actions/system/in/") + action}}}}},
                                   {"mode", "button"}, {"path", "/user/hand/" + side + "/input/" + control}});
            }
        }
        system["chords"] = std::move(chords);
        system["sources"] = std::move(sources);
        bindings["controller_type"] = "nice_touch";
        bindings["name"] = "Nice Touch Dashboard";
        atomic_write(argv[2], bindings.dump(2) + "\n", 0644);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
