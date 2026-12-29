// Runs Meta's extended-volume pose regression model (EVPR) for Touch Plus on the CPU.
//
// The model comes from the user's own Quest 3 update (quest/quest_models.py). It was compiled
// for Qualcomm's Hexagon NPU, so it can't be run as it is: this decodes the int8 weights out
// of the compiled graph and runs the same network in float. See docs/evpr.md for the layout.
//
// Inputs are what the Quest's tracking cameras see: two "glacier" views of 640x512 and two
// "canyon" views of 640x480, plus each controller's orientation relative to the headset.
// Outputs are seven points on each controller in the headset frame, their standard
// deviations, and the controller pose fitted to them.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace evpr {

// Choices the compiled graph doesn't settle by itself. The defaults follow UmeFrame's decoding
// of the same compiler's output; docs/evpr.md says which ones are still unconfirmed.
struct Layout {
    bool mirror = false;             // kernels left-right the other way round
    bool stem_mirror = true;         // the 1-channel first conv matches conv35..49 (left-right reversed)
    // Stride-2 convs store their taps grouped by input phase. Bit n set: conv n (0 = 32->64,
    // 1 = 64->128, 2 = 128->256, 3 = 1024->300, 4 = 300->300) uses the stride-1 order instead.
    unsigned s2_plain = 0;
    int canyon_top = 4;              // rows of padding above the 120-row canyon views (of 8)
    std::array<int, 4> views = {2, 0, 1, 3};  // canyon 0, glacier 0, glacier 1, canyon 1
};

struct Inputs {
    const uint8_t *glacier[2];  // 640x512, row-major, stride 640
    const uint8_t *canyon[2];   // 640x480
    // Per controller, left then right: the first two rows of R_HmdDevice_Device.
    float orientation[2][6];
};

struct Pose {
    float points[7][3];   // metres, headset frame
    float stdev[7][3];
    float rotation[3][3];  // control points to headset frame
    float translation[3];
    float rms;             // fit residual of the points, metres
};

// The decoded network in float (and original int8/requant parameters for guest-mode U8 graphs).
struct Layer {
    std::string name;
    int cin = 0, cout = 0, stride = 1, pad = 0;  // 3x3 convs; the fully connected layers are 1x1
    std::vector<float> w;     // [cout][cin][3][3], or [cout][cin]
    std::vector<float> bias;  // [cout]
    float lo = -3.0e38f, hi = 3.0e38f;  // output clamp: ReLU and the uint8 range of the output
    // Original quantized parameters from model.ptl (populated for conv layers).
    std::vector<int8_t> q_w;     // [cout][cin][3][3]
    std::vector<uint32_t> q_mult;  // [cout], QNN float16 multiplier word
    std::vector<int32_t> q_bias;   // [cout], stored int32 bias (includes zp_in and zp_out terms)
    float in_scale = 0, out_scale = 0;
    int in_zero = 0, out_zero = 0;
    bool relu = false;
};
struct Weights {
    std::vector<Layer> convs;  // conv34..conv49 (the first 7 per view, conv42 over all 4 views)
    std::vector<Layer> fcs;    // fc57, fc60, fc72, fc75 (deviation head), fc64, fc68 (points)
    float head_lo, head_hi;    // clamp of the 268 head inputs
    float stdev_scale[42], stdev_offset[42], stdev_mul, stdev_add;
};

// What the network itself reads, after the CPU-side image shrink.
constexpr int kViewRows = 130, kViewCols = 162;  // 128x160 plus a 1-pixel border
struct Prepared {
    std::vector<float> views;  // 4 x kViewRows x kViewCols, in network order
    float orientation[12];
};

struct Timing {
    double total_ms = 0, backbone_ms = 0, head_ms = 0;
};

class Model {
public:
    // Reads model.ptl and decodes it. Throws std::runtime_error, saying why, if the file isn't
    // the model this was written for.
    explicit Model(const std::string &ptl, const Layout &layout = Layout(), int threads = 0);
    ~Model();
    Model(const Model &) = delete;
    Model &operator=(const Model &) = delete;

    std::array<Pose, 2> Run(const Inputs &in, Timing *timing = nullptr);

    // The pieces of Run, for running the network elsewhere: shrink the images, run the tail
    // on CPU after an INT8 guest backbone (layers = 7 for conv34..40 or 9 for conv34..43),
    // and turn the network's 42 points and 42 deviations (hand, point, axis) into poses.
    void Prepare(const Inputs &in, Prepared &out) const;
    void PrepareU8(const Inputs &in, std::vector<uint8_t> &views_u8, float orientation[12]) const;
    std::array<Pose, 2> RunTail(int start_layer, const uint8_t *feature_u8, const float orientation[12],
                                Timing *timing = nullptr);
    static std::array<Pose, 2> Finish(const float points[42], const float stdev[42]);
    Weights Export() const;
    // One line per layer: decoded scale against the one recorded in the graph.
    std::string Report() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// The seven points the model predicts, in the controller's frame.
extern const float kControlPoints[7][3];
// Best rigid fit of kControlPoints onto `points` (Kabsch). Fills rotation, translation and rms.
void Align(Pose &pose);

}  // namespace evpr
