#include "../app/modes.h"

#include <cassert>

using namespace nt;

namespace {
const std::string left = "2ada30dbe5f2", right = "121c61df5ced";
Json report(bool l = false, bool r = false) {
    return Json::array({{{"serial", left}, {"role", "left"}, {"connected", l}},
                        {{"serial", right}, {"role", "right"}, {"connected", r}}});
}

void auto_mode() {
    Modes m("auto", 0);
    assert(!m.decide(30).quest);  // no driver report
    m.report(report(), 1);
    assert(!m.decide(14.9).quest);
    m.quest_paired = false;
    assert(!m.decide(15).quest);
    m.quest_paired = true;
    auto decision = m.decide(15);
    assert(decision.quest && decision.scan);

    Modes resting("auto", 0);
    for (int time = 0; time <= 60; ++time) {
        resting.report(report(true, true), time);
        decision = resting.decide(time);
        assert(!decision.quest && decision.probe);
    }
    // A controller missing from a fresh snapshot counts as disconnected.
    resting.report(Json::array({report()[0]}), 61);
    decision = resting.decide(61);
    assert(!decision.quest && !decision.probe && !resting.frames.at(right).connected);
    assert(resting.decide(63).quest);
}

Modes quest_session() {
    Modes m("auto", 0);
    m.report(report(), 20);
    assert(m.decide(20).quest);
    m.quest_started(20);
    return m;
}

void frame_adverts() {
    {
        auto m = quest_session();
        m.adverts({{left, 0}}, 24);
        m.adverts({{left, 1}}, 24.25);
        assert(m.decide(24.25).quest);
        m.adverts({{left, 2}}, 24.5);
        assert(!m.decide(24.5).quest && m.reason.find("left woke") != std::string::npos);
    }
    {
        auto m = quest_session();
        for (unsigned i = 0; i < 40; ++i) {
            m.adverts({{left, i + 1}}, 20 + i * .25);
            assert(m.decide(20 + i * .25).quest);
        }
        m.adverts({{left, 40}}, 34);
        m.adverts({{left, 42}}, 34.25);
        assert(!m.decide(34.25).quest);
    }
    {
        auto m = quest_session();
        m.adverts({{left, 0}}, 24);
        m.adverts({{left, 1}}, 25);
        m.adverts({{left, 2}}, 28);
        assert(m.decide(28).quest);
    }
    {
        auto m = quest_session();
        m.adverts({{left, 50}}, 20.1);
        m.adverts({{left, 50}}, 24.1);
        m.adverts({{left, 2}}, 24.3);
        assert(!m.decide(24.3).quest);
    }
}

void mode_and_handover() {
    Modes fixed_frame("frame", 0);
    fixed_frame.report(report(), 100);
    assert(!fixed_frame.decide(100).quest);
    Modes fixed_quest("quest", 0);
    fixed_quest.report(report(), 0);
    auto decision = fixed_quest.decide(0);
    assert(decision.quest && !decision.scan);
    fixed_quest.quest_started(0);
    fixed_quest.adverts({{left, 0}}, 4);
    fixed_quest.adverts({{left, 5}}, 4.25);
    assert(fixed_quest.decide(4.25).quest);
    fixed_quest.set_mode("frame", 5);
    assert(!fixed_quest.decide(5).quest);

    auto m = quest_session();
    m.request("frame", 21);
    assert(!m.decide(21).quest);
    m.report(report(), 22);
    assert(!m.decide(22).quest);
    m.report(report(true), 23);
    m.request("quest", 24);
    decision = m.decide(24);
    assert(decision.handover && !decision.quest && !decision.probe);
    m.request("frame", 25);
    assert(!m.decide(25).handover && m.decide(25).probe);
    m.touch_woke("left", 26);
    assert(m.decide(26).handover);
    m.report(report(), 27);
    assert(m.decide(27).quest);

    Modes timeout("auto", 0);
    timeout.report(report(true), 20);
    timeout.request("quest", 20);
    assert(timeout.decide(20).handover);
    timeout.report(report(true), 40);
    assert(timeout.decide(40).quest);

    Modes changed("frame", 0);
    changed.report(report(false, true), 1);
    changed.touch_woke("right", 1);
    assert(!changed.decide(1).handover);
    changed.set_mode("quest", 2);
    assert(changed.decide(2).handover);
    changed.report(report(), 3);
    assert(changed.decide(3).quest);
}

std::vector<double> play(TouchWake& detector, const std::vector<double>& times, uint64_t id = 1) {
    std::vector<double> woke;
    for (double time : times) {
        detector.clock = time;
        if (detector.heard(id, false)) woke.push_back(time);
    }
    return woke;
}
std::vector<double> windows(double start, double gap, int count, std::vector<double> times = {}) {
    for (int i = 0; i < count; ++i) {
        times.push_back(start + i * gap);
        times.push_back(start + i * gap + .1);
    }
    return times;
}

void wake_detection() {
    TouchWake detector({});
    assert(play(detector, windows(.5, 1.2, 60)).empty());
    detector = TouchWake({});
    std::vector<double> times;
    double time = .5;
    for (int i = 0; i < 5; ++i)
        for (double gap : {1.2, 2.4, 1.2, 3.6, 1.2, 1.2, 2.4, 3.6, 1.2}) times.push_back(time += gap);
    assert(play(detector, times).empty());
    detector = TouchWake({});
    times = windows(.7, 4.2, 40);
    times.insert(times.end(), {169, 169.6});
    assert(play(detector, times).empty());
    detector = TouchWake({});
    times = windows(.7, 4.2, 10);
    times.insert(times.end(), {44.8, 46, 47.1, 49.7, 50.8, 51.5});
    const auto wakes = play(detector, times);
    assert(!wakes.empty() && wakes.front() <= 50.8);
    detector = TouchWake({});
    assert(play(detector, {30, 31.2, 32.4}) == std::vector<double>{32.4});
    detector = TouchWake({});
    assert(play(detector, windows(.5, 1.2, 10)).empty());
    assert(play(detector, {30, 31.2, 32.4}) == std::vector<double>{32.4});
    detector = TouchWake({});
    std::vector<std::pair<double, uint64_t>> requests;
    for (double t : windows(.7, 4.2, 10)) requests.emplace_back(t, 1);
    for (double t : windows(.3, 1.2, 35)) requests.emplace_back(t, 2);
    std::sort(requests.begin(), requests.end());
    for (const auto& [t, id] : requests) {
        detector.clock = t;
        assert(!detector.heard(id, false));
    }
    assert(detector.armed(1) && !detector.armed(2));

    detector = TouchWake({1});
    times = {2};
    time = 2;
    for (double gap : {1.2, 1.2, 4.3, 8.5, 9.6, 2.5, 1.0, 2.3, 1.0, 1.2, 1.2, 5.0, 1.1, 1.2})
        times.push_back(time += gap);
    assert(play(detector, times).empty());
    detector = TouchWake({1});
    assert(play(detector, windows(20, 1.2, 30)).empty());
    detector = TouchWake({1});
    times = windows(40, 4.2, 9, windows(20, 1.2, 10));
    times.insert(times.end(), {80, 81.1, 82.2});
    assert(play(detector, times) == std::vector<double>{82.2});
    detector = TouchWake({1});
    assert(play(detector, {70, 71.2, 72.4}) == std::vector<double>{72.4});
}

TouchWake settled() {
    TouchWake detector({1});
    assert(play(detector, windows(.7, 4.2, 12)).empty());
    assert(detector.armed(1));
    return detector;
}
void quick_wake() {
    auto detector = settled();
    detector.clock += 3.5;
    assert(!detector.heard(1, true));
    detector.clock += 1.2;
    assert(detector.heard(1, true));
    detector = settled();
    for (double gap : {4.2, .6, 4.2}) {
        detector.clock += gap;
        assert(!detector.heard(1, true));
    }
    detector = TouchWake({1});
    assert(play(detector, windows(.5, 1.2, 20)).empty());
    assert(!detector.armed(1));
    detector.clock += 1.2;
    assert(detector.heard(1, true));
    detector = settled();
    detector.clock += 3.5;
    assert(!detector.heard(1, false));
    detector.clock += 1.2;
    assert(!detector.heard(1, false));
    detector.clock += 1.2;
    assert(detector.heard(1, false));
}
void unpaired() {
    // With nothing paired, every mode stays on the Frame controllers and never powers them off.
    Modes m("quest", 0);
    m.quest_paired = false;
    m.report(report(true, false), 1);
    auto decision = m.decide(1);
    assert(!decision.quest && !decision.handover && !decision.probe && m.owner == "frame");
    m.set_mode("auto", 2);
    m.request("quest", 2);
    decision = m.decide(30);
    assert(!decision.quest && !decision.handover && !m.handover_since);

    // Once paired, a hold keeps auto from switching while the Frame controllers reconnect.
    m.quest_paired = true;
    m.report(report(), 30);
    m.hold(45);
    assert(!m.decide(44).quest);
    assert(m.decide(45).quest);
}

void probe_rates() {
    // The probe runs only while the Frame pair rests and the headset moves.
    const Motion set_down{{.005, .02}}, head{{.1, .3}};
    assert(probe_period(set_down, head, settle_seconds) == resting_period);
    assert(probe_period(set_down, head, 1) == settling_period);
    assert(!probe_period(set_down, {{.005, .02}}, 10));  // headset lying still
    assert(!probe_period(set_down, {}, 10));             // headset untracked
    assert(!probe_period({}, head, 10));                 // Frame pair untracked
    assert(!probe_period({{.03, .05}}, head, 10));       // held still
    assert(!probe_period({{.2, .5}}, head, 10));
    assert(!probe_period({{1, .5}}, head, 10));
}
}
int main() {
    auto_mode();
    frame_adverts();
    mode_and_handover();
    wake_detection();
    quick_wake();
    probe_rates();
    unpaired();
    log("Controller switching tests passed");
}
