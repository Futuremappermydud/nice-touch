#include "../evpr/evpr.h"

#include <cassert>
#include <cmath>

// Align() recovers a known pose from the seven control points, and reports noise as residual.
int main() {
    const double angle = 0.7, axis[3] = {0.48, 0.6, 0.64};  // unit axis
    const double c = std::cos(angle), s = std::sin(angle), t = 1 - c;
    const double R[3][3] = {
        {t * axis[0] * axis[0] + c, t * axis[0] * axis[1] - s * axis[2], t * axis[0] * axis[2] + s * axis[1]},
        {t * axis[0] * axis[1] + s * axis[2], t * axis[1] * axis[1] + c, t * axis[1] * axis[2] - s * axis[0]},
        {t * axis[0] * axis[2] - s * axis[1], t * axis[1] * axis[2] + s * axis[0], t * axis[2] * axis[2] + c},
    };
    const double T[3] = {0.12, -0.3, -0.45};
    evpr::Pose pose{};
    for (int i = 0; i < 7; ++i)
        for (int r = 0; r < 3; ++r)
            pose.points[i][r] = float(R[r][0] * evpr::kControlPoints[i][0] + R[r][1] * evpr::kControlPoints[i][1] +
                                      R[r][2] * evpr::kControlPoints[i][2] + T[r]);
    evpr::Align(pose);
    for (int r = 0; r < 3; ++r) {
        assert(std::fabs(pose.translation[r] - T[r]) < 1e-5);
        for (int k = 0; k < 3; ++k) assert(std::fabs(pose.rotation[r][k] - R[r][k]) < 1e-5);
    }
    assert(pose.rms < 1e-5);

    pose.points[3][2] += 0.007f;  // one point 7 mm off
    evpr::Align(pose);
    assert(pose.rms > 0.002 && pose.rms < 0.003);
}
