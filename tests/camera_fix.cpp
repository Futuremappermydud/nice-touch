#include "../steamvr/src/camera_fix.h"

#include <cassert>
#include <string>

using namespace nice_touch;

namespace {
// Poses like XRService's: integrated from an acceleration along X, with a camera frame every
// eighth sample whose correction is spread over the samples after it.
struct Tracker {
    CameraFix fix;
    XrPose pose{};
    double correction = 0, heading = 0;
    int step = 0;
    Tracker() {
        pose.time = 100;
        pose.q[0] = 1;
        // The published acceleration includes a bias the velocity doesn't; it must not matter.
        pose.acceleration[0] = 0.15;
        pose.acceleration[1] = -9.80665;
        fix.Observe(pose);
    }
    // `slide` is the speed, in m/s, at which the cameras keep pushing the position one way.
    void run(double seconds, double accel, bool seen, double slide = 0, double dt = 0.004) {
        for (int n = int(seconds / dt + 0.5); n > 0; --n) {
            pose.time += dt;
            const double before = pose.velocity[0];
            pose.velocity[0] += accel * dt;
            if (seen && ++step % 8 == 0) correction += (step % 16 ? 2e-4 : -2e-4) + slide * 8 * dt;
            pose.position[0] += (before + pose.velocity[0]) / 2 * dt + correction * 0.3;
            correction *= 0.7;
            fix.Observe(pose);
            fix.Observe(pose);  // the driver polls faster than XRService publishes
        }
    }
    // Back and forth, as a hand moves.
    void move(double seconds, bool seen = true, double slide = 0) {
        for (double t = 0; t < seconds - 1e-9; t += 0.8) {
            run(0.2, 2, seen, slide);
            run(0.4, -2, seen, slide);
            run(0.2, 2, seen, slide);
        }
    }
    void turn(double radians) {  // the pose's heading, without the gyro turning
        heading += radians;
        pose.q[0] = std::cos(heading / 2);
        pose.q[2] = std::sin(heading / 2);
    }
    bool lost(const char *reason) const { return fix.Lost() && std::string(fix.Reason()).find(reason) != std::string::npos; }
};

void tracked() {
    Tracker t;
    for (int i = 0; i < 10; ++i) {
        t.move(0.8);
        assert(!t.fix.Lost());
    }
    t.run(0.5, 10, true);  // a fast swing
    assert(!t.fix.Lost());
}
void coasting() {
    Tracker t;
    t.move(1.6);
    const double left = t.pose.position[0];
    t.run(0.7, 0.5, false);
    assert(t.lost("lost sight") && t.pose.position[0] - left > 0.03);
    t.run(5, 0, false);
    assert(t.fix.Lost());
    t.pose.velocity[0] = 0;
    t.run(1, 0, true);
    assert(!t.fix.Lost());

    Tracker still;  // at rest the cameras may have nothing to correct
    still.run(1, 0, true);
    still.run(5, 0, false);
    assert(!still.fix.Lost());
}
void sliding() {
    Tracker t;
    t.move(1.6);
    t.run(1, 0, true, 0.1);
    assert(t.lost("disagree"));
    t.run(2, 0, true, 0.1);
    assert(t.fix.Lost());
    t.run(1, 0, true);
    assert(!t.fix.Lost());
}
void heading_flip() {
    Tracker t;
    t.move(1.6);
    t.turn(2.36);
    t.run(0.004, 0, true);
    assert(t.lost("heading"));  // at once, before the pose is used
    t.run(15, 0, true);         // looking steady proves nothing
    assert(t.fix.Lost());
    t.turn(-2.36);
    t.run(0.5, 0, true);
    assert(!t.fix.Lost());

    Tracker wrong;  // the first heading was the wrong one: believe the new one once it has tracked movement
    wrong.move(1.6);
    wrong.turn(2.36);
    wrong.run(0.4, 0, true);
    assert(wrong.fix.Lost());
    wrong.move(3.2);
    assert(!wrong.fix.Lost());
}
void discontinuity() {
    Tracker t;
    t.move(.8);
    auto bad = t.pose;
    bad.time += .001;
    bad.q[0] = NAN;
    assert(!CameraFix::Valid(bad));
    t.fix.Observe(bad);
    t.pose.position[0] += .3;
    t.run(.004, 0, true);
    assert(t.lost("jumped"));
    t.run(.5, 0, true);
    assert(!t.fix.Lost());
}
void restart() {
    Tracker t;
    t.move(1.6);
    t.turn(2.36);
    t.run(0.1, 0, true);
    assert(t.fix.Lost());
    t.pose.time += 1;  // a new stream has nothing to be compared with
    t.run(0.1, 0, true);
    assert(!t.fix.Lost());
}
}

int main() {
    tracked();
    coasting();
    sliding();
    heading_flip();
    discontinuity();
    restart();
}
