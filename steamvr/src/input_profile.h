#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace nice_touch {

// Steam Link's peer has the Frame profile and render models. Nice Touch's local
// profile, synthetic compositor actions and generated render models only exist here.
struct InputProfile {
    bool frame = false;
    bool stylus = false;  // the MX Ink; in Steam Link mode it still uses the Frame profile
    bool thumbstick = false;
    std::string left_first = "/input/x", left_second = "/input/y";
    bool grip_click = false;

    static InputProfile Frame(const nlohmann::json &profile) {
        const auto &sources = profile.at("input_source");
        auto supports = [&](const char *path, const char *hand) {
            if (!sources.contains(path) || !sources.at(path).is_object()) return false;
            const auto &button = sources.at(path);
            return button.value("click", true) && button.value("side", hand) == std::string(hand);
        };
        if (profile.at("controller_type") != "frame_controller" || !sources.contains("/input/system") ||
            !sources.contains("/input/trigger") || !sources.contains("/input/grip") ||
            !supports("/input/a", "right") || !supports("/input/b", "right") ||
            !(sources.contains("/input/thumbstick") || sources.contains("/input/joystick")))
            throw std::runtime_error("unsupported Frame input profile");
        InputProfile result;
        result.frame = true;
        result.thumbstick = sources.contains("/input/thumbstick");
        result.grip_click = sources.at("/input/grip").value("click", false);
        // On Frame, all four letter buttons are on the right hand. Match the
        // left Touch buttons to the lower and outer positions on the D-pad.
        if (supports("/input/dpad_down", "left") && supports("/input/dpad_left", "left")) {
            result.left_first = "/input/dpad_down";
            result.left_second = "/input/dpad_left";
        } else if (!supports("/input/x", "left") || !supports("/input/y", "left")) {
            if (!supports("/input/a", "left") || !supports("/input/b", "left"))
                throw std::runtime_error("no supported left-hand Frame buttons");
            result.left_first = "/input/a";
            result.left_second = "/input/b";
        }
        return result;
    }

    const char *Type() const { return frame ? "frame_controller" : stylus ? "nice_touch_stylus" : "nice_touch"; }
    const char *Path() const {
        return frame ? "{frame_controller}/input/frame_controller_profile.json"
             : stylus ? "{nice_touch}/input/stylus_profile.json" : "{nice_touch}/input/touch_plus_profile.json";
    }
    const char *Registered(bool right) const {
        if (frame) return right ? "Steam_Frame_Controller_Right" : "Steam_Frame_Controller_Left";
        return stylus ? "nice_touch/stylus" : right ? "nice_touch/touch_plus_right" : "nice_touch/touch_plus_left";
    }
    std::string Face(bool right, bool first) const {
        if (right) return first ? "/input/a" : "/input/b";
        return first ? left_first : left_second;
    }
    std::string Stick() const { return thumbstick ? "/input/thumbstick" : "/input/joystick"; }
};

}  // namespace nice_touch
