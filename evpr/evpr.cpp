#include "evpr.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace evpr {

const float kControlPoints[7][3] = {
    {0, 0, 0}, {0.1f, 0, 0}, {0, 0.1f, 0}, {0, 0, 0.1f},
    {-0.0707f, -0.0707f, 0}, {-0.0707f, 0, -0.0707f}, {0, -0.0707f, -0.0707f},
};

namespace {

[[noreturn]] void Fail(const std::string &what) { throw std::runtime_error("EVPR model: " + what); }

// ------------------------------------------------------------------ the compiled graph
//
// Offsets into the BoltNN blob of extended_volume_pose_regression/release (SHA-256 7c26eb59...,
// Quest 3 builds 52433670036000520 and 53145330037100520). Each was found from the layout
// and checked against the blob: zero padding where the shapes say, and a pruned output
// channel (all-zero weights) wherever the bias block says zero. Load() repeats both checks.
constexpr size_t kBlobSize = 8904064;

struct ConvSpec {
    const char *name;
    uint32_t weights, tail;  // tail: the last 44 output channels when stored as their own chunk
    int cin, cout, stride, pad;
    uint32_t params;         // per 32 outputs: 32 multiplier words, then 32 int32 biases
    float weight_scale;
    float out_scale;         // 0: not recorded, derived from the previous layer
    int out_zero, phase;     // phase: index in Layout::s2_plain, or -1 for stride 1
    bool relu;
};

const ConvSpec kConvs[] = {
    {"conv34", 0xb6234, 0, 1, 32, 1, 0, 0x82673c, 0.057996504f, 0.016154146f, 0, -1, true},
    {"conv35", 0x173734, 0, 32, 64, 2, 1, 0x82763c, 0.0043392335f, 0.0045142737f, 0, 0, true},
    {"conv36", 0xb6734, 0, 64, 64, 1, 1, 0x82683c, 0.0084794313f, 0.0039982796f, 0, -1, true},
    {"conv37", 0x177f34, 0, 64, 128, 2, 1, 0x82783c, 0.0046661277f, 0.0038804042f, 0, 1, true},
    {"conv38", 0xbf734, 0, 128, 128, 1, 1, 0x826a3c, 0.0051532988f, 0.0040356149f, 0, -1, true},
    {"conv39", 0x189f34, 0, 128, 256, 2, 1, 0x827c3c, 0.0074477065f, 0.0048259404f, 0, 2, true},
    {"conv40", 0xe3734, 0, 256, 256, 1, 1, 0x826e3c, 0.008561613f, 0.010560299f, 0, -1, true},
    {"conv42", 0x474f34, 0, 1024, 300, 2, 1, 0x82a23c, 0.0094240885f, 0.0068181804f, 0, 3, true},
    {"conv43", 0x1d1f34, 0, 300, 300, 1, 1, 0x82843c, 0.0078071519f, 0.0071435231f, 0, -1, true},
    // The stride-2 layer has a separate 44-channel tail. Its 34 pruned outputs
    // match conv45's unused inputs. Storage order differs from execution order.
    {"conv44", 0x744f34, 0x7f8f3c, 300, 300, 2, 1, 0x82ac3c, 0.01701461f, 0, 0, 4, true},
    {"conv45", 0x2b2f34, 0, 300, 300, 1, 1, 0x828e3c, 0.009819068f, 0, 0, -1, true},
    {"conv46", 0x393f34, 0, 300, 300, 1, 1, 0x82983c, 0.02152266f, 0, 0, -1, true},
    {"conv49", 0x2234, 0, 300, 256, 1, 0, 0x825f3c, 0.0021339846f, 0.01565991f, 114, -1, false},
};
constexpr float kImageScale = 0.0039196536f;  // the graph's input quantization (1/255.12)

struct FcSpec {
    const char *name;
    uint32_t weights;
    int cin, cout;
    uint32_t params;
    float weight_scale, in_scale, out_scale;
    int in_zero, out_zero;
    bool relu;
};
const FcSpec kFcs[] = {
    {"fc57", 0x849cf8, 268, 208, 0x8667f8, 0.0064790659f, 0.011062106f, 0.0075107547f, 116, 0, true},
    {"fc60", 0x8587f8, 208, 160, 0x865df8, 0.0039598122f, 0.0075107547f, 0.005827826f, 0, 0, true},
    {"fc72", 0x8609f8, 160, 96, 0x8662f8, 0.0033173501f, 0.005827826f, 0.0047476259f, 0, 0, true},
    {"fc75", 0x8645f8, 96, 42, 0x8665f8, 0.0017934726f, 0.0047476259f, 0.0021621252f, 0, 255, false},
};
// The points head runs in float on the CPU in Meta's runtime too.
constexpr uint32_t kFc64Weights = 0x86c600, kFc64Bias = 0x86c400;  // 96x160, 96
constexpr uint32_t kFc68Weights = 0x868480, kFc68Bias = 0x868300;  // 42x96, 42
constexpr uint32_t kStdevScale = 0x868180, kStdevOffset = 0x868080;  // 42 each, before the sigmoid
constexpr uint32_t kStdevMul = 0x867f00, kStdevAdd = 0x867e00;       // after it

float Half(uint16_t h) {
    const int e = (h >> 10) & 0x1f, m = h & 0x3ff;
    float v = e == 0 ? std::ldexp(float(m), -24) : std::ldexp(float(m | 0x400), e - 25);
    return h & 0x8000 ? -v : v;
}

// ------------------------------------------------------------------ threads

class Pool {
public:
    explicit Pool(int n) {
        try {
            for (int i = 1; i < n; ++i) workers_.emplace_back([this] { Work(); });
        } catch (...) {
            Stop();
            throw;
        }
    }
    ~Pool() { Stop(); }
    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        for (auto &t : workers_) t.join();
    }
    int size() const { return int(workers_.size()) + 1; }
    // Calls fn(i) for i in [0, n), spread over the threads.
    void For(int n, const std::function<void(int)> &fn) {
        if (n <= 1 || workers_.empty()) {
            for (int i = 0; i < n; ++i) fn(i);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            fn_ = &fn;
            count_ = n;
            next_ = 0;
            busy_ = int(workers_.size());
            ++generation_;
        }
        wake_.notify_all();
        Drain();
        std::unique_lock<std::mutex> lock(mutex_);
        done_.wait(lock, [this] { return busy_ == 0; });
        fn_ = nullptr;
    }

private:
    void Drain() {
        for (int i; (i = next_.fetch_add(1)) < count_;) (*fn_)(i);
    }
    void Work() {
        uint64_t seen = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [&] { return stop_ || generation_ != seen; });
                if (stop_) return;
                seen = generation_;
            }
            Drain();
            std::lock_guard<std::mutex> lock(mutex_);
            if (--busy_ == 0) done_.notify_one();
        }
    }
    std::vector<std::thread> workers_;
    std::mutex mutex_;
    std::condition_variable wake_, done_;
    const std::function<void(int)> *fn_ = nullptr;
    std::atomic<int> next_{0};
    int count_ = 0, busy_ = 0;
    uint64_t generation_ = 0;
    bool stop_ = false;
};

// ------------------------------------------------------------------ layers

// NHWC activations. A 3x3 conv is a GEMM over rows of 9*cin gathered inputs; the weights are
// packed in 16-output panels so the inner loop vectorizes.
constexpr int kPanel = 16;

struct Conv {
    std::string name;
    int cin = 0, cout = 0, k = 3, stride = 1, pad = 0;
    std::vector<float> packed;  // [cout/16][9*cin][16]
    std::vector<float> bias;    // padded to the panel
    float lo = 0, hi = 0;       // the uint8 range of the output
    std::vector<int8_t> q_w;
    std::vector<uint32_t> q_mult;
    std::vector<int32_t> q_bias;
    float in_scale = 0, out_scale = 0;
    int in_zero = 0, out_zero = 0;
    bool relu = false;
    int cout_padded() const { return (cout + kPanel - 1) / kPanel * kPanel; }
};

struct Fc {
    std::string name;
    int cin = 0, cout = 0;
    std::vector<float> w, bias;  // [cout][cin]
    float lo = -3.0e38f, hi = 3.0e38f;
};

void Pack(Conv &c, const std::vector<float> &oihw) {
    const int K = 9 * c.cin, P = c.cout_padded();
    c.packed.assign(size_t(P) * K, 0.f);
    for (int o = 0; o < c.cout; ++o)
        for (int i = 0; i < c.cin; ++i)
            for (int t = 0; t < 9; ++t)
                c.packed[(size_t(o / kPanel) * K + t * c.cin + i) * kPanel + o % kPanel] = oihw[(size_t(o) * c.cin + i) * 9 + t];
}

// out[y][x][o] for rows [y0, y1) of the output. The gathered inputs are packed four pixels at a
// time, k-major ([pixel/4][9*cin][4]), so one step multiplies 4 pixels by 16 outputs.
void ConvRows(const Conv &c, const float *in, int H, int W, float *out, int OW, int y0, int y1, std::vector<float> &col) {
    const int K = 9 * c.cin, P = c.cout_padded(), groups = (OW + 3) / 4;
    col.resize(size_t(groups) * K * 4);
    for (int y = y0; y < y1; ++y) {
        std::fill(col.begin(), col.end(), 0.f);
        for (int x = 0; x < OW; ++x) {
            float *dst = &col[size_t(x / 4) * K * 4 + x % 4];
            for (int ky = 0; ky < 3; ++ky)
                for (int kx = 0; kx < 3; ++kx) {
                    const int iy = y * c.stride + ky - c.pad, ix = x * c.stride + kx - c.pad;
                    if (iy < 0 || iy >= H || ix < 0 || ix >= W) continue;
                    const float *src = in + (size_t(iy) * W + ix) * c.cin;
                    float *d = dst + size_t(ky * 3 + kx) * c.cin * 4;
                    for (int i = 0; i < c.cin; ++i) d[i * 4] = src[i];
                }
        }
        float *orow = out + size_t(y) * OW * c.cout;
        for (int g = 0; g < groups; ++g) {
            const float *A = &col[size_t(g) * K * 4];
            const int rows = std::min(4, OW - g * 4);
            for (int p = 0; p < P / kPanel; ++p) {
                const float *B = &c.packed[size_t(p) * K * kPanel];
                float acc[4][kPanel];
#if defined(__aarch64__)
                float32x4_t a[4][4];
                for (int j = 0; j < 4; ++j) {
                    const float32x4_t bias = vld1q_f32(&c.bias[p * kPanel + j * 4]);
                    for (int r = 0; r < 4; ++r) a[r][j] = bias;
                }
                for (int k = 0; k < K; ++k) {
                    const float32x4_t v = vld1q_f32(A + size_t(k) * 4);
                    const float *b = B + size_t(k) * kPanel;
                    const float32x4_t b0 = vld1q_f32(b), b1 = vld1q_f32(b + 4), b2 = vld1q_f32(b + 8), b3 = vld1q_f32(b + 12);
                    a[0][0] = vfmaq_laneq_f32(a[0][0], b0, v, 0);
                    a[0][1] = vfmaq_laneq_f32(a[0][1], b1, v, 0);
                    a[0][2] = vfmaq_laneq_f32(a[0][2], b2, v, 0);
                    a[0][3] = vfmaq_laneq_f32(a[0][3], b3, v, 0);
                    a[1][0] = vfmaq_laneq_f32(a[1][0], b0, v, 1);
                    a[1][1] = vfmaq_laneq_f32(a[1][1], b1, v, 1);
                    a[1][2] = vfmaq_laneq_f32(a[1][2], b2, v, 1);
                    a[1][3] = vfmaq_laneq_f32(a[1][3], b3, v, 1);
                    a[2][0] = vfmaq_laneq_f32(a[2][0], b0, v, 2);
                    a[2][1] = vfmaq_laneq_f32(a[2][1], b1, v, 2);
                    a[2][2] = vfmaq_laneq_f32(a[2][2], b2, v, 2);
                    a[2][3] = vfmaq_laneq_f32(a[2][3], b3, v, 2);
                    a[3][0] = vfmaq_laneq_f32(a[3][0], b0, v, 3);
                    a[3][1] = vfmaq_laneq_f32(a[3][1], b1, v, 3);
                    a[3][2] = vfmaq_laneq_f32(a[3][2], b2, v, 3);
                    a[3][3] = vfmaq_laneq_f32(a[3][3], b3, v, 3);
                }
                for (int r = 0; r < 4; ++r)
                    for (int j = 0; j < 4; ++j) vst1q_f32(&acc[r][j * 4], a[r][j]);
#else
                for (int r = 0; r < 4; ++r)
                    for (int j = 0; j < kPanel; ++j) acc[r][j] = c.bias[p * kPanel + j];
                for (int k = 0; k < K; ++k) {
                    const float *b = B + size_t(k) * kPanel, *v = A + size_t(k) * 4;
                    for (int r = 0; r < 4; ++r)
                        for (int j = 0; j < kPanel; ++j) acc[r][j] += v[r] * b[j];
                }
#endif
                const int n = std::min(kPanel, c.cout - p * kPanel);
                for (int r = 0; r < rows; ++r)
                    for (int j = 0; j < n; ++j)
                        orow[size_t(g * 4 + r) * c.cout + p * kPanel + j] = std::min(c.hi, std::max(c.lo, acc[r][j]));
            }
        }
    }
}

void FcRun(const Fc &f, const float *in, float *out) {
    for (int o = 0; o < f.cout; ++o) {
        float s = f.bias[o];
        for (int i = 0; i < f.cin; ++i) s += f.w[size_t(o) * f.cin + i] * in[i];
        out[o] = std::min(f.hi, std::max(f.lo, s));
    }
}

}  // namespace

// ------------------------------------------------------------------ the model

struct Model::Impl {
    Layout layout;
    std::vector<Conv> convs;  // in kConvs order
    Fc fc[4], fc64, fc68;
    float stdev_scale[42], stdev_offset[42], stdev_mul, stdev_add;
    std::vector<std::string> report;
    std::unique_ptr<Pool> pool;
    // Scratch, reused between runs.
    Prepared prepared;
    std::vector<float> a, b, trunk;
    std::vector<std::vector<float>> cols;

    void Load(const std::vector<uint8_t> &blob);
    void Backbone(int v, Conv *const *layers, int count);
    void Layer(const Conv &c, const float *in, int H, int W, std::vector<float> &out, int &OH, int &OW);
};

namespace {

std::vector<uint8_t> ReadBlob(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) Fail("can't open " + path);
    std::vector<uint8_t> zip((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    // archive/data.pkl is stored uncompressed in the zip; the blob is a pickled string in it
    // (BINUNICODE, holding the raw bytes).
    const std::string member = "archive/data.pkl";
    for (size_t at = 0; at + 30 < zip.size(); ++at) {
        if (std::memcmp(&zip[at], "PK\3\4", 4) != 0) continue;
        uint16_t method, name_len, extra_len;
        uint32_t size;
        std::memcpy(&method, &zip[at + 8], 2);
        std::memcpy(&size, &zip[at + 18], 4);
        std::memcpy(&name_len, &zip[at + 26], 2);
        std::memcpy(&extra_len, &zip[at + 28], 2);
        if (at + 30 + name_len > zip.size()) break;
        if (std::string(reinterpret_cast<char *>(&zip[at + 30]), name_len) != member) continue;
        if (method != 0) Fail("data.pkl is compressed");
        const size_t data = at + 30 + name_len + extra_len;
        // The local header may leave the size to a data descriptor, so search to the end of the file.
        (void)size;
        for (size_t p = data; p + 5 + kBlobSize <= zip.size(); ++p) {
            uint32_t n;
            std::memcpy(&n, &zip[p + 1], 4);
            if ((zip[p] == 'X' || zip[p] == 'B') && n == kBlobSize) return std::vector<uint8_t>(zip.begin() + p + 5, zip.begin() + p + 5 + n);
        }
        Fail("no compiled graph of the expected size in " + path + ": is it a different model?");
    }
    Fail(path + " isn't a TorchScript archive");
}

}  // namespace

void Model::Impl::Load(const std::vector<uint8_t> &blob) {
    auto i8 = [&](size_t off) { return int8_t(blob[off]); };
    auto u32 = [&](size_t off) {
        uint32_t v;
        std::memcpy(&v, &blob[off], 4);
        return v;
    };
    auto f32 = [&](size_t off) {
        float v;
        std::memcpy(&v, &blob[off], 4);
        return v;
    };
    // Multiplier word and stored bias of output o.
    auto param = [&](uint32_t params, int o, uint32_t &word, float &m, int32_t &bias) {
        const size_t block = params + size_t(o / 32) * 256;
        word = u32(block + (o % 32) * 4);
        if (word != u32(block)) Fail("multipliers differ within a block");
        m = Half(uint16_t(word));
        bias = int32_t(u32(block + 128 + (o % 32) * 4));
    };
    std::ostringstream log;
    char line[200];

    const int kS1[9] = {0, 1, 2, 3, 4, 5, 6, 7, 8};
    const int kS2[9] = {0, 4, 1, 6, 8, 7, 2, 5, 3};  // stored index at kh*3+kw (before the mirror)
    float scale_in = kImageScale;
    int zero_in = 0;
    std::vector<bool> pruned;
    for (const ConvSpec &s : kConvs) {
        Conv c;
        c.name = s.name;
        c.cin = s.cin;
        c.cout = s.cout;
        c.stride = s.stride;
        c.pad = s.pad;
        c.in_scale = scale_in;
        c.in_zero = zero_in;
        c.out_zero = s.out_zero;
        c.relu = s.relu;
        std::vector<float> w(size_t(s.cout) * s.cin * 9, 0.f);
        c.q_w.assign(size_t(s.cout) * s.cin * 9, 0);
        std::vector<bool> live(s.cout, false);
        const bool plain = s.phase < 0 || (layout.s2_plain >> s.phase & 1);
        const int *order = plain ? kS1 : kS2;
        const int cg = (s.cin + 31) / 32, nb = (s.cout + 31) / 32;
        if (s.cin == 1) {
            // The first conv: 9 taps (10 allocated), each 32 outputs x 4 bytes, input in byte 0.
            for (int t = 0; t < 10; ++t)
                for (int o = 0; o < 32; ++o)
                    for (int k = 0; k < 4; ++k) {
                        const int8_t q = i8(s.weights + (t * 32 + o) * 4 + k);
                        if ((t == 9 || k) && q) Fail(std::string(s.name) + ": padding isn't zero");
                        if (t == 9 || k) continue;
                        const int kh = t / 3, kw = layout.stem_mirror ? 2 - t % 3 : t % 3;
                        w[size_t(o) * 9 + kh * 3 + kw] = q * s.weight_scale;
                        c.q_w[size_t(o) * 9 + kh * 3 + kw] = q;
                        live[o] = live[o] || q;
                    }
        } else {
            // [cout/32][cin/32][tap][8][32 out][4 in]; a separate chunk for the last 44 outputs.
            for (int bo = 0; bo < nb; ++bo)
                for (int bi = 0; bi < cg; ++bi)
                    for (int t = 0; t < 9; ++t)
                        for (int r = 0; r < 8; ++r)
                            for (int o = 0; o < 32; ++o)
                                for (int k = 0; k < 4; ++k) {
                                    size_t off = (((size_t(bo) * cg + bi) * 9 + t) * 8 + r) * 128 + o * 4 + k;
                                    off += s.tail && bo >= 8 ? s.tail - size_t(8) * cg * 9216 : s.weights;
                                    const int8_t q = i8(off);
                                    const int out = bo * 32 + o, in = bi * 32 + r * 4 + k;
                                    if (out >= s.cout || in >= s.cin) {
                                        if (q) Fail(std::string(s.name) + ": padding isn't zero");
                                        continue;
                                    }
                                    int tap = 0;  // the stored tap t is kernel position (kh, kw)
                                    for (int p = 0; p < 9; ++p)
                                        if (order[p] == t) tap = p;
                                    const int kh = tap / 3, kw = layout.mirror ? tap % 3 : 2 - tap % 3;
                                    w[(size_t(out) * s.cin + in) * 9 + kh * 3 + kw] = q * s.weight_scale;
                                    c.q_w[(size_t(out) * s.cin + in) * 9 + kh * 3 + kw] = q;
                                    live[out] = live[out] || q;
                                }
        }
        // A pruned output has no weights or bias. The next layer must ignore it,
        // including all four copies at the view join. This also disambiguates
        // the three 300x300 layers whose activation scales are absent.
        for (int i = 0; !pruned.empty() && i < s.cin; ++i) {
            if (!pruned[i % pruned.size()]) continue;
            for (int o = 0; o < s.cout; ++o) {
                const float *taps = &w[(size_t(o) * s.cin + i) * 9];
                if (std::any_of(taps, taps + 9, [](float q) { return q != 0; }))
                    Fail(std::string(s.name) + ": weights use a pruned input");
            }
        }
        pruned.resize(s.cout);
        // Bias in output units: stored = b + zp_out / (m 2^-9), and s_in s_w = s_out m / 512.
        uint32_t w0 = 0;
        float m0 = 0;
        int32_t b0 = 0;
        param(s.params, 0, w0, m0, b0);
        const float out_scale = s.out_scale ? s.out_scale : scale_in * s.weight_scale * 512 / m0;
        const float derived = scale_in * s.weight_scale * 512 / m0;
        c.out_scale = out_scale;
        c.bias.assign(c.cout_padded(), 0.f);
        c.q_mult.resize(s.cout);
        c.q_bias.resize(s.cout);
        int pruned_mismatch = 0;
        for (int o = 0; o < s.cout; ++o) {
            uint32_t word = 0;
            float m;
            int32_t stored;
            param(s.params, o, word, m, stored);
            if (stored == 0 && live[o]) ++pruned_mismatch;
            pruned[o] = !live[o] && stored == 0;
            c.bias[o] = (float(stored) * m / 512 - float(s.out_zero)) * out_scale;
            c.q_mult[o] = word;
            c.q_bias[o] = stored;
        }
        if (pruned_mismatch > 1) Fail(std::string(s.name) + ": weights don't line up with the biases");
        c.lo = (0 - s.out_zero) * out_scale;
        c.hi = (255 - s.out_zero) * out_scale;
        if (s.relu) c.lo = std::max(c.lo, 0.f);
        snprintf(line, sizeof line, "%-7s %4d->%-4d s%d  scale in %.6g out %.6g (from the multiplier %.6g, %+.1e)\n", s.name, s.cin,
                 s.cout, s.stride, scale_in, out_scale, derived, derived / out_scale - 1);
        log << line;
        Pack(c, w);
        convs.push_back(std::move(c));
        scale_in = out_scale;
        zero_in = s.out_zero;
    }

    for (int n = 0; n < 4; ++n) {
        const FcSpec &s = kFcs[n];
        Fc &f = fc[n];
        f.name = s.name;
        f.cin = s.cin;
        f.cout = s.cout;
        f.w.assign(size_t(s.cout) * s.cin, 0.f);
        f.bias.assign(s.cout, 0.f);
        const int R = (s.cin + 3) / 4, nb = (s.cout + 31) / 32;
        std::vector<int64_t> sum(s.cout, 0);
        for (int bo = 0; bo < nb; ++bo)
            for (int r = 0; r < R; ++r)
                for (int o = 0; o < 32; ++o)
                    for (int k = 0; k < 4; ++k) {
                        const int8_t q = i8(s.weights + ((size_t(bo) * R + r) * 32 + o) * 4 + k);
                        const int out = bo * 32 + o, in = r * 4 + k;
                        if (out >= s.cout || in >= s.cin) {
                            if (q) Fail(std::string(s.name) + ": padding isn't zero");
                            continue;
                        }
                        f.w[size_t(out) * s.cin + in] = q * s.weight_scale;
                        sum[out] += q;
                    }
        uint32_t w0 = 0;
        float m0;
        int32_t b0;
        param(s.params, 0, w0, m0, b0);
        const float derived = s.in_scale * s.weight_scale * 512 / m0;
        for (int o = 0; o < s.cout; ++o) {
            uint32_t word = 0;
            float m;
            int32_t stored;
            param(s.params, o, word, m, stored);
            // stored = b - zp_in sum(w) + zp_out / (m 2^-9)
            const double b = double(stored) + double(s.in_zero) * double(sum[o]) - double(s.out_zero) * 512 / m;
            f.bias[o] = float(b * s.in_scale * s.weight_scale);
        }
        f.lo = (0 - s.out_zero) * s.out_scale;
        f.hi = (255 - s.out_zero) * s.out_scale;
        if (s.relu) f.lo = std::max(f.lo, 0.f);
        snprintf(line, sizeof line, "%-7s %4d->%-4d     scale in %.6g out %.6g (from the multiplier %.6g, %+.1e)\n", s.name, s.cin,
                 s.cout, s.in_scale, s.out_scale, derived, derived / s.out_scale - 1);
        log << line;
    }

    auto floats = [&](uint32_t off, int n, std::vector<float> &out) {
        out.resize(n);
        for (int i = 0; i < n; ++i) {
            out[i] = f32(off + 4 * i);
            if (!std::isfinite(out[i])) Fail("float head isn't where it should be");
        }
    };
    fc64.name = "fc64";
    fc64.cin = 160;
    fc64.cout = 96;
    floats(kFc64Weights, 96 * 160, fc64.w);
    floats(kFc64Bias, 96, fc64.bias);
    fc64.lo = 0;  // ReLU
    fc68.name = "fc68";
    fc68.cin = 96;
    fc68.cout = 42;
    floats(kFc68Weights, 42 * 96, fc68.w);
    floats(kFc68Bias, 42, fc68.bias);
    std::vector<float> t;
    floats(kStdevScale, 42, t);
    std::copy(t.begin(), t.end(), stdev_scale);
    floats(kStdevOffset, 42, t);
    std::copy(t.begin(), t.end(), stdev_offset);
    stdev_mul = f32(kStdevMul);
    stdev_add = f32(kStdevAdd);
    if (stdev_scale[0] != 4.f || stdev_offset[0] != -3.f || std::fabs(stdev_mul - 0.9999f) > 1e-6f || std::fabs(stdev_add - 1e-4f) > 1e-9f)
        Fail("standard deviation constants aren't what they should be");
    report.push_back(log.str());
}

void Model::Impl::Layer(const Conv &c, const float *in, int H, int W, std::vector<float> &out, int &OH, int &OW) {
    OH = (H + 2 * c.pad - 3) / c.stride + 1;
    OW = (W + 2 * c.pad - 3) / c.stride + 1;
    out.resize(size_t(OH) * OW * c.cout);
    const int chunks = std::min(OH, pool->size() * 2);
    if (cols.size() < size_t(chunks)) cols.resize(chunks);
    pool->For(chunks, [&](int i) {
        ConvRows(c, in, H, W, out.data(), OW, OH * i / chunks, OH * (i + 1) / chunks, cols[i]);
    });
}

Model::Model(const std::string &ptl, const Layout &layout, int threads) : impl_(new Impl) {
    auto views = layout.views;
    std::sort(views.begin(), views.end());
    if (views != std::array<int, 4>{0, 1, 2, 3}) Fail("views must be a permutation of 0123");
    if (layout.canyon_top < 0 || layout.canyon_top > 8) Fail("canyon padding must be in 0..8");
    if (layout.s2_plain > 31) Fail("invalid stride-2 tap mask");
    if (threads < 0 || threads > 256) Fail("invalid thread count");
    impl_->layout = layout;
    impl_->pool.reset(new Pool(threads > 0 ? threads : std::max(1u, std::thread::hardware_concurrency())));
    impl_->Load(ReadBlob(ptl));
}

Model::~Model() = default;

std::string Model::Report() const { return impl_->report.empty() ? "" : impl_->report[0]; }

void Model::Prepare(const Inputs &in, Prepared &out) const {
    const Impl &m = *impl_;
    // 4x4 average pool to 160x128, the canyon views padded from 120 rows; then a 1-pixel
    // border for the first conv, which has no padding of its own.
    const uint8_t *sources[4] = {in.glacier[0], in.glacier[1], in.canyon[0], in.canyon[1]};
    out.views.assign(size_t(4) * kViewRows * kViewCols, 0.f);
    for (int v = 0; v < 4; ++v) {
        const int src = m.layout.views[v];
        const uint8_t *img = sources[src];
        const int rows = src < 2 ? 128 : 120, top = src < 2 ? 0 : m.layout.canyon_top;
        float *dst = &out.views[size_t(v) * kViewRows * kViewCols];
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < 160; ++x) {
                int s = 0;
                for (int dy = 0; dy < 4; ++dy)
                    for (int dx = 0; dx < 4; ++dx) s += img[(y * 4 + dy) * 640 + x * 4 + dx];
                dst[(y + top + 1) * kViewCols + x + 1] = s / (16 * 255.f);
            }
    }
    for (int h = 0; h < 2; ++h)
        for (int i = 0; i < 6; ++i) out.orientation[h * 6 + i] = in.orientation[h][i];
}

void Model::PrepareU8(const Inputs &in, std::vector<uint8_t> &views_u8, float orientation[12]) const {
    const Impl &m = *impl_;
    const uint8_t *sources[4] = {in.glacier[0], in.glacier[1], in.canyon[0], in.canyon[1]};
    views_u8.assign(size_t(4) * kViewRows * kViewCols, 0);
    for (int v = 0; v < 4; ++v) {
        const int src = m.layout.views[v];
        const uint8_t *img = sources[src];
        const int rows = src < 2 ? 128 : 120, top = src < 2 ? 0 : m.layout.canyon_top;
        uint8_t *dst = &views_u8[size_t(v) * kViewRows * kViewCols];
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < 160; ++x) {
                int s = 0;
                for (int dy = 0; dy < 4; ++dy)
                    for (int dx = 0; dx < 4; ++dx) s += img[(y * 4 + dy) * 640 + x * 4 + dx];
                dst[(y + top + 1) * kViewCols + x + 1] = uint8_t((s + 8) >> 4);
            }
    }
    for (int h = 0; h < 2; ++h)
        for (int i = 0; i < 6; ++i) orientation[h * 6 + i] = in.orientation[h][i];
}

std::array<Pose, 2> Model::RunTail(int start_layer, const uint8_t *feature_u8, const float orientation[12], Timing *timing) {
    Impl &m = *impl_;
    if (start_layer != 7 && start_layer != 9) Fail("unsupported guest split layer");
    const auto t0 = std::chrono::steady_clock::now();
    int H = start_layer == 7 ? 16 : 8;
    int W = start_layer == 7 ? 20 : 10;
    const int C = start_layer == 7 ? 1024 : 300;
    const Conv &prev = m.convs[start_layer - 1];
    m.trunk.resize(size_t(H) * W * C);
    for (size_t i = 0; i < m.trunk.size(); ++i)
        m.trunk[i] = float(int(feature_u8[i]) - prev.out_zero) * prev.out_scale;
    const float *x = m.trunk.data();
    int OH = H, OW = W;
    std::vector<float> *bufs[2] = {&m.a, &m.b};
    for (int l = start_layer; l < 13; ++l) {
        m.Layer(m.convs[l], x, H, W, *bufs[l & 1], OH, OW);
        x = bufs[l & 1]->data();
        H = OH;
        W = OW;
    }
    const auto t1 = std::chrono::steady_clock::now();
    float feat[268] = {};
    for (int p = 0; p < H * W; ++p)
        for (int c = 0; c < 256; ++c) feat[c] += x[p * 256 + c] / float(H * W);
    for (int i = 0; i < 12; ++i) feat[256 + i] = orientation[i];
    for (float &f : feat) f = std::min((255 - 116) * kFcs[0].in_scale, std::max(-116 * kFcs[0].in_scale, f));
    float h1[208], h2[160], h3[96], h4[42], p1[96], p2[42];
    FcRun(m.fc[0], feat, h1);
    FcRun(m.fc[1], h1, h2);
    FcRun(m.fc[2], h2, h3);
    FcRun(m.fc[3], h3, h4);
    FcRun(m.fc64, h2, p1);
    FcRun(m.fc68, p1, p2);
    float stdev[42];
    for (int i = 0; i < 42; ++i) stdev[i] = m.stdev_mul / (1 + std::exp(-(h4[i] * m.stdev_scale[i] + m.stdev_offset[i]))) + m.stdev_add;
    const std::array<Pose, 2> poses = Finish(p2, stdev);
    const auto t2 = std::chrono::steady_clock::now();
    if (timing) {
        timing->backbone_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        timing->head_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        timing->total_ms = timing->backbone_ms + timing->head_ms;
    }
    return poses;
}

std::array<Pose, 2> Model::Finish(const float points[42], const float stdev[42]) {
    std::array<Pose, 2> poses{};
    for (int h = 0; h < 2; ++h) {
        for (int p = 0; p < 7; ++p)
            for (int k = 0; k < 3; ++k) {
                poses[h].points[p][k] = points[(h * 7 + p) * 3 + k];
                poses[h].stdev[p][k] = stdev[(h * 7 + p) * 3 + k];
            }
        Align(poses[h]);
    }
    return poses;
}

Weights Model::Export() const {
    const Impl &m = *impl_;
    Weights out;
    for (const Conv &c : m.convs) {
        Layer l;
        l.name = c.name;
        l.cin = c.cin;
        l.cout = c.cout;
        l.stride = c.stride;
        l.pad = c.pad;
        const int K = 9 * c.cin;
        l.w.resize(size_t(c.cout) * K);
        for (int o = 0; o < c.cout; ++o)
            for (int i = 0; i < c.cin; ++i)
                for (int t = 0; t < 9; ++t)
                    l.w[(size_t(o) * c.cin + i) * 9 + t] = c.packed[(size_t(o / kPanel) * K + t * c.cin + i) * kPanel + o % kPanel];
        l.bias.assign(c.bias.begin(), c.bias.begin() + c.cout);
        l.lo = c.lo;
        l.hi = c.hi;
        l.q_w = c.q_w;
        l.q_mult = c.q_mult;
        l.q_bias = c.q_bias;
        l.in_scale = c.in_scale;
        l.out_scale = c.out_scale;
        l.in_zero = c.in_zero;
        l.out_zero = c.out_zero;
        l.relu = c.relu;
        out.convs.push_back(std::move(l));
    }
    for (const Fc *f : {&m.fc[0], &m.fc[1], &m.fc[2], &m.fc[3], &m.fc64, &m.fc68}) {
        Layer l;
        l.name = f->name;
        l.cin = f->cin;
        l.cout = f->cout;
        l.w = f->w;
        l.bias = f->bias;
        l.lo = f->lo;
        l.hi = f->hi;
        out.fcs.push_back(std::move(l));
    }
    out.head_lo = -116 * kFcs[0].in_scale;
    out.head_hi = (255 - 116) * kFcs[0].in_scale;
    std::copy(m.stdev_scale, m.stdev_scale + 42, out.stdev_scale);
    std::copy(m.stdev_offset, m.stdev_offset + 42, out.stdev_offset);
    out.stdev_mul = m.stdev_mul;
    out.stdev_add = m.stdev_add;
    return out;
}

std::array<Pose, 2> Model::Run(const Inputs &in, Timing *timing) {
    Impl &m = *impl_;
    const auto t0 = std::chrono::steady_clock::now();
    Prepare(in, m.prepared);
    // Each view through the shared backbone, then the views side by side as 1024 channels.
    std::vector<float> stacked(16 * 20 * 1024);
    for (int v = 0; v < 4; ++v) {
        int H = 130, W = 162, OH, OW;
        const float *x = &m.prepared.views[size_t(v) * kViewRows * kViewCols];
        std::vector<float> *bufs[2] = {&m.a, &m.b};
        for (int l = 0; l < 7; ++l) {
            m.Layer(m.convs[l], x, H, W, *bufs[l & 1], OH, OW);
            x = bufs[l & 1]->data();
            H = OH;
            W = OW;
        }
        for (int p = 0; p < 16 * 20; ++p) std::memcpy(&stacked[size_t(p) * 1024 + v * 256], x + size_t(p) * 256, 256 * sizeof(float));
    }
    int H = 16, W = 20, OH, OW;
    const float *x = stacked.data();
    std::vector<float> *bufs[2] = {&m.a, &m.b};
    for (int l = 7; l < 13; ++l) {
        m.Layer(m.convs[l], x, H, W, *bufs[l & 1], OH, OW);
        x = bufs[l & 1]->data();
        H = OH;
        W = OW;
    }
    const auto t1 = std::chrono::steady_clock::now();
    // Average of the 2x3 map, then the orientations; quantized to the head's input range.
    float feat[268] = {};
    for (int p = 0; p < H * W; ++p)
        for (int c = 0; c < 256; ++c) feat[c] += x[p * 256 + c] / float(H * W);
    for (int i = 0; i < 12; ++i) feat[256 + i] = m.prepared.orientation[i];
    for (float &f : feat) f = std::min((255 - 116) * kFcs[0].in_scale, std::max(-116 * kFcs[0].in_scale, f));
    float h1[208], h2[160], h3[96], h4[42], p1[96], p2[42];
    FcRun(m.fc[0], feat, h1);
    FcRun(m.fc[1], h1, h2);
    FcRun(m.fc[2], h2, h3);
    FcRun(m.fc[3], h3, h4);
    FcRun(m.fc64, h2, p1);
    FcRun(m.fc68, p1, p2);
    float stdev[42];
    for (int i = 0; i < 42; ++i) stdev[i] = m.stdev_mul / (1 + std::exp(-(h4[i] * m.stdev_scale[i] + m.stdev_offset[i]))) + m.stdev_add;
    const std::array<Pose, 2> poses = Finish(p2, stdev);
    const auto t2 = std::chrono::steady_clock::now();
    if (timing) {
        timing->backbone_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        timing->head_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        timing->total_ms = timing->backbone_ms + timing->head_ms;
    }
    return poses;
}

// ------------------------------------------------------------------ pose fit

namespace {
// Eigenvectors of a symmetric 4x4 matrix (Jacobi); returns the one with the largest eigenvalue.
void LargestEigenvector(double a[4][4], double out[4]) {
    double v[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    for (int sweep = 0; sweep < 50; ++sweep) {
        double off = 0;
        for (int p = 0; p < 4; ++p)
            for (int q = p + 1; q < 4; ++q) off += a[p][q] * a[p][q];
        if (off < 1e-30) break;
        for (int p = 0; p < 4; ++p)
            for (int q = p + 1; q < 4; ++q) {
                if (std::fabs(a[p][q]) < 1e-300) continue;
                const double theta = (a[q][q] - a[p][p]) / (2 * a[p][q]);
                const double t = (theta >= 0 ? 1 : -1) / (std::fabs(theta) + std::sqrt(theta * theta + 1));
                const double c = 1 / std::sqrt(t * t + 1), s = t * c;
                for (int k = 0; k < 4; ++k) {
                    const double akp = a[k][p], akq = a[k][q];
                    a[k][p] = c * akp - s * akq;
                    a[k][q] = s * akp + c * akq;
                }
                for (int k = 0; k < 4; ++k) {
                    const double apk = a[p][k], aqk = a[q][k];
                    a[p][k] = c * apk - s * aqk;
                    a[q][k] = s * apk + c * aqk;
                }
                for (int k = 0; k < 4; ++k) {
                    const double vkp = v[k][p], vkq = v[k][q];
                    v[k][p] = c * vkp - s * vkq;
                    v[k][q] = s * vkp + c * vkq;
                }
            }
    }
    int best = 0;
    for (int i = 1; i < 4; ++i)
        if (a[i][i] > a[best][best]) best = i;
    for (int k = 0; k < 4; ++k) out[k] = v[k][best];
}
}  // namespace

void Align(Pose &pose) {
    // Horn's quaternion method: rotation taking the centred control points onto the centred points.
    double cp[3] = {}, cq[3] = {};
    for (int i = 0; i < 7; ++i)
        for (int k = 0; k < 3; ++k) {
            cp[k] += kControlPoints[i][k] / 7.0;
            cq[k] += pose.points[i][k] / 7.0;
        }
    double S[3][3] = {};
    for (int i = 0; i < 7; ++i)
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) S[r][c] += (kControlPoints[i][r] - cp[r]) * (pose.points[i][c] - cq[c]);
    double N[4][4] = {
        {S[0][0] + S[1][1] + S[2][2], S[1][2] - S[2][1], S[2][0] - S[0][2], S[0][1] - S[1][0]},
        {S[1][2] - S[2][1], S[0][0] - S[1][1] - S[2][2], S[0][1] + S[1][0], S[2][0] + S[0][2]},
        {S[2][0] - S[0][2], S[0][1] + S[1][0], -S[0][0] + S[1][1] - S[2][2], S[1][2] + S[2][1]},
        {S[0][1] - S[1][0], S[2][0] + S[0][2], S[1][2] + S[2][1], -S[0][0] - S[1][1] + S[2][2]},
    };
    double q[4];
    LargestEigenvector(N, q);
    const double w = q[0], x = q[1], y = q[2], z = q[3];
    const double R[3][3] = {
        {1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
        {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
        {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)},
    };
    double err = 0;
    for (int r = 0; r < 3; ++r) {
        pose.translation[r] = float(cq[r] - (R[r][0] * cp[0] + R[r][1] * cp[1] + R[r][2] * cp[2]));
        for (int c = 0; c < 3; ++c) pose.rotation[r][c] = float(R[r][c]);
    }
    for (int i = 0; i < 7; ++i)
        for (int r = 0; r < 3; ++r) {
            const double p = R[r][0] * kControlPoints[i][0] + R[r][1] * kControlPoints[i][1] + R[r][2] * kControlPoints[i][2] + pose.translation[r];
            err += (p - pose.points[i][r]) * (p - pose.points[i][r]);
        }
    pose.rms = float(std::sqrt(err / 7));
}

}  // namespace evpr
