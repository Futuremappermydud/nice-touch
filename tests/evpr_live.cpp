#include "../evpr/live.h"
#include "../steamvr/src/input_profile.h"

#include <cassert>
#include <filesystem>
#include <iostream>

using namespace evpr;

namespace {
void tracking() {
    Position anchor{.1, .2, -.4};
    Measurement m{10, 100, {.11, .25, -.4}, .003, .025, .1, 1};
    Fallback filter;
    double held[3]{};
    auto observe = [&](bool visible) {
        m.time += .033;
        if (visible) filter.Optical(m.time, anchor.data());
        filter.Observe(m, m.time + .02, visible, anchor);
    };
    observe(false);
    assert(!filter.Take(held)); // no optical lock
    for (int i = 0; i < 3; ++i) observe(true);
    // A late result for an exposure before the dropout calibrates bias only.
    m.time += .033;
    filter.Optical(m.time, anchor.data());
    filter.Observe(m, m.time + .08, false, {.4, .2, -.4});
    assert(!filter.Take(held));
    m.position[0] += .05;
    observe(false);
    assert(filter.Take(held));
    assert(std::abs(held[0] - .1325) < 1e-6 && held[1] == .2 && held[2] == -.4);
    assert(!filter.Take(held)); // no integrating the same result twice
    filter.Observe(m, m.time + .03, false, anchor);
    assert(!filter.Take(held));
    m.position[0] += .5;
    observe(false);
    assert(!filter.Take(held)); // implausible jump
    m.position[0] -= .5;
    for (int bad = 0; bad < 7; ++bad) {
        auto sample = m;
        sample.time += .033;
        if (bad == 0) sample.sigma = .047;
        if (bad == 1) sample.rms = .03;
        if (bad == 2) sample.rotation_error = .8;
        if (bad == 3) sample.position[2] = NAN;
        if (bad == 4) sample.sigma = NAN;
        filter.Observe(sample, sample.time + (bad == 5 ? .2 : bad == 6 ? -.01 : .01), false, anchor);
        assert(!filter.Take(held));
        m.time = sample.time;
        for (int i = 0; i < 3; ++i) observe(true);
    }
    m.time += .4;
    observe(false);
    assert(!filter.Take(held));
    for (int i = 0; i < 3; ++i) observe(true);
    filter.Reset();
    observe(false);
    assert(!filter.Take(held));
}

void coordinates() {
    // 90 degrees about world Y, with a translated headset.
    float head[] = {0,0,1,1, 0,1,0,2, -1,0,0,3};
    for (int hand : {0, 1}) {
        // A raw render pose equal to the head leaves the inverse local model rotation.
        Matrix r = Relative(head, head, hand);
        assert(std::abs(r[0][0] - .786) < .002);
        assert((r[0][2] > 0) == bool(hand));
        Pose p{};
        r = {{{1,0,0}, {0,1,0}, {0,0,1}}};
        for (int i = 0; i < 3; ++i) p.rotation[i][i] = 1;
        p.translation[2] = -.5;
        for (auto &point : p.stdev) for (auto &s : point) s = .025;
        auto m = Measure(p, head, r, 45, hand, 10);
        assert(m.serial == 45 && m.time == 10 && m.hand == unsigned(hand));
        assert(std::abs(m.sigma - .025) < 1e-6 && m.rotation_error == 0);
        assert(Distance(m.position, {.4911, 1.9864752, hand ? 3.0144 : 2.9856}) < 1e-6);
    }
}

void profile() {
    using nice_touch::InputProfile;
    InputProfile local;
    assert(std::string(local.Type()) == "nice_touch");
    InputProfile touch;
    touch.native_touch = true;
    assert(!touch.frame && std::string(touch.Type()) == "oculus_touch");
    assert(std::string(touch.Path()) == "{oculus}/input/touch_profile.json");
    assert(touch.Stick() == "/input/joystick" && touch.Face(false, true) == "/input/x");
    assert(!local.frame && local.Face(false, true) == "/input/x" && local.Stick() == "/input/joystick");
    nlohmann::json profile = {{"controller_type", "frame_controller"}};
    for (auto path : {"/input/a", "/input/b", "/input/system", "/input/trigger", "/input/thumbstick"})
        profile["input_source"][path] = {{"type", "button"}};
    profile["input_source"]["/input/grip"] = {{"click", true}};
    auto frame = InputProfile::Frame(profile);
    assert(frame.frame && frame.grip_click && frame.Stick() == "/input/thumbstick");
    assert(frame.Face(false, false) == "/input/b" && std::string(frame.Type()) == "frame_controller");
    profile["input_source"]["/input/x"] = profile["input_source"]["/input/y"] = {{"side", "left"}};
    assert(InputProfile::Frame(profile).Face(false, false) == "/input/y");
    for (auto path : {"/input/a", "/input/b", "/input/x", "/input/y"})
        profile["input_source"][path]["side"] = "right";
    try { InputProfile::Frame(profile); assert(false); } catch (const std::runtime_error &) {}
    for (auto path : {"/input/dpad_down", "/input/dpad_left"})
        profile["input_source"][path] = {{"side", "left"}, {"click", true}};
    frame = InputProfile::Frame(profile);
    assert(frame.Face(false, true) == "/input/dpad_down" && frame.Face(false, false) == "/input/dpad_left");
    assert(frame.Face(true, true) == "/input/a" && frame.Face(true, false) == "/input/b");
    profile["input_source"].erase("/input/system");
    try { InputProfile::Frame(profile); assert(false); } catch (const std::runtime_error &) {}
}

void mapping() {
    auto path = std::filesystem::temp_directory_path() / ("evpr-test-" + std::to_string(getpid()));
    std::ofstream file(path, std::ios::binary);
    file << R"({"version":1,"gain":1,"cameras":[["a",1056,1024,5],["b",1056,1024,5],["c",640,480,5],["d",640,480,5]]})" << '\n';
    std::vector<uint32_t> map(640 * (512 + 480) * 2, UINT32_MAX);
    map[0] = 16 + 16 * 32; // midpoint of four pixels
    map.back() = (2 * 1056 * 1024 + 640 * 480) << 10;
    file.write(reinterpret_cast<char *>(map.data()), map.size() * 4);
    file.close();
    Projection projection(path);
    std::filesystem::remove(path);
    std::vector<uint8_t> large(1056 * 1024, 10), small(640 * 480, 40);
    large[0] = 50;
    assert(!projection.Push("a", 1, large, 10));
    assert(!projection.Push("b", 1, large, 10));
    assert(!projection.Push("c", 1, small, 40));
    assert(!projection.Push("d", 1, small, 1)); // short exposure
    assert(!projection.Push("d", 1.02, small, 40)); // skew
    assert(!projection.Push("a", 1.02, large, 10));
    assert(!projection.Push("b", 1.02, large, 10));
    assert(projection.Push("c", 1.02, small, 40) == 1.02);
    assert(!projection.Push("c", 1.021, small, 40));
    Inputs in{};
    projection.Render(in);
    assert(in.glacier[0][0] == 20 && in.glacier[0][1] == 0 && in.canyon[1][640 * 480 - 1] == 40);
}
}

int main() {
    tracking();
    coordinates();
    profile();
    mapping();
}
