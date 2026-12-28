#include "hxfg.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <stdexcept>

namespace evpr {

namespace {

[[noreturn]] void Fail(const std::string &what) { throw std::runtime_error("EVPR graph: " + what); }

// ------------------------------------------------------------------ HXFG v1 (hexecutor/native/tensor/graph.h)

constexpr uint32_t kNone = 0xffffffffu;
enum : uint32_t { kConv = 1, kAdd = 3, kConcat = 9, kMean = 10, kLogistic = 11, kBinary = 13, kSlice = 16, kConvU8 = 39 };
enum : uint32_t { kBinAdd = 0, kBinMul = 2, kBinMin = 4, kBinMax = 5 };
enum : uint32_t { kActNone = 0, kActRelu = 1, kActRelu6 = 3 };
enum : uint32_t { kDtypeF32 = 0, kDtypeU8 = 3 };

uint32_t Pad32(uint32_t c) { return (c + 31) & ~31u; }
size_t Align128(size_t n) { return (n + 127) & ~size_t(127); }

// The native preflight's per-op HMX scratch budget (graph.c, hxfg_writer.hmx_fits).
bool HmxFits(uint64_t tiles, uint64_t out_stride) {
    return tiles <= 128 && tiles * 2048 + tiles * 32 * out_stride * 2 + out_stride * 64 + 4096 + tiles * 256 <= 0x100000;
}
// Above this K tile count the FP16 plan's im2col tile can't hold a 3x3 conv (fp16_blockers).
constexpr uint32_t kMaxTiles = 126;

uint16_t ToHalf(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000;
    const int e = int((x >> 23) & 0xff) - 127 + 15;
    uint32_t m = x & 0x7fffff;
    if (((x >> 23) & 0xff) == 0xff) return uint16_t(sign | 0x7c00 | (m ? 0x200 : 0));
    if (e >= 31) return uint16_t(sign | 0x7c00);
    if (e <= 0) {
        if (e < -10) return uint16_t(sign);
        m |= 0x800000;
        const int shift = 14 - e;
        uint32_t h = m >> shift;
        const uint32_t rest = m & ((1u << shift) - 1), half = 1u << (shift - 1);
        if (rest > half || (rest == half && (h & 1))) ++h;
        return uint16_t(sign | h);
    }
    uint32_t h = (uint32_t(e) << 10) | (m >> 13);
    const uint32_t rest = m & 0x1fff;
    if (rest > 0x1000 || (rest == 0x1000 && (h & 1))) ++h;  // may carry into the exponent: correct
    return uint16_t(sign | h);
}

struct Tensor {
    uint32_t h, w, c, stride, dtype;
};
struct Op {
    uint32_t kind, x, y, z, out;
    uint32_t p[11];
};

class Graph {
public:
    Graph() { pool_.assign(128, 0); }  // keep offset 0 free: no real constant reads as "absent"

    uint32_t Add(uint32_t h, uint32_t w, uint32_t c, uint32_t stride = 0, uint32_t dtype = kDtypeF32) {
        tensors_.push_back({h, w, c, stride ? stride : Pad32(c), dtype});
        return uint32_t(tensors_.size() - 1);
    }
    const Tensor &operator[](uint32_t id) const { return tensors_[id]; }

    uint32_t Emit(const void *data, size_t bytes) {
        std::string key(static_cast<const char *>(data), bytes);
        auto it = seen_.find(key);
        if (it != seen_.end()) return it->second;
        const size_t at = Align128(pool_.size());
        pool_.resize(at);
        pool_.insert(pool_.end(), key.begin(), key.end());
        seen_[key] = uint32_t(at);
        return uint32_t(at);
    }
    uint32_t Emit(const std::vector<float> &v) { return Emit(v.data(), v.size() * 4); }
    // A per-channel vector padded with zeros to the tensor's channel stride.
    uint32_t Channels(const float *v, uint32_t c) {
        std::vector<float> padded(Pad32(c), 0.f);
        std::copy(v, v + c, padded.begin());
        return Emit(padded);
    }

    uint32_t Push(uint32_t kind, uint32_t x, uint32_t y, uint32_t out, std::initializer_list<uint32_t> p) {
        Op op{kind, x, y, kNone, out, {}};
        std::copy(p.begin(), p.end(), op.p);
        ops_.push_back(op);
        return out;
    }

    // y = x op c per channel.
    uint32_t Binary(uint32_t x, uint32_t operation, const float *c) {
        const Tensor t = tensors_[x];
        const uint32_t offset = Channels(c, t.c);
        return Push(kBinary, x, kNone, Add(t.h, t.w, t.c), {operation, 1, offset, 0});
    }
    uint32_t Binary(uint32_t x, uint32_t operation, float c) {
        return Binary(x, operation, std::vector<float>(tensors_[x].c, c).data());
    }
    // The CPU engine's clamp to the uint8 range of a quantized output (lo already applied when
    // the op ends in a ReLU and lo is 0).
    uint32_t Clamp(uint32_t x, float lo, float hi, bool relu) {
        if (lo > -1e38f && !(relu && lo == 0.f)) x = Binary(x, kBinMax, lo);
        if (hi < 1e38f) x = Binary(x, kBinMin, hi);
        return x;
    }

    // A 3x3 conv (or a 1x1 fully connected layer on a 1x1 map) over input parts that together
    // make up the layer's input channels, in order. Each piece of the work is sized to fit the
    // HMX budget: inputs too deep become channel slices summed with ADD, and outputs too wide
    // become channel chunks joined with CONCAT.
    // act: kActRelu6 when the layer's clamp has been folded into it (FoldClamps), and then no
    // separate clamp follows.
    uint32_t Conv(std::vector<uint32_t> parts, const Layer &l, int k, uint32_t oh, uint32_t ow, uint32_t act) {
        const bool relu = act != kActNone;
        struct Part {
            uint32_t tensor, offset, count;
        };
        std::vector<Part> split;
        uint32_t offset = 0;
        for (uint32_t id : parts) {
            const Tensor t = tensors_[id];
            const uint32_t step = k > 1 && (uint32_t(k * k) * t.c + 31) / 32 > kMaxTiles ? 128 : t.c;
            for (uint32_t lo = 0; lo < t.c; lo += step) {
                const uint32_t n = std::min(step, t.c - lo);
                uint32_t piece = id;
                if (n != t.c) piece = Push(kSlice, id, kNone, Add(t.h, t.w, n), {0, 0, lo});
                split.push_back({piece, offset + lo, n});
            }
            offset += t.c;
        }
        if (offset != uint32_t(l.cin)) Fail(l.name + ": input channels don't add up");
        uint32_t tiles = 0;
        for (const Part &p : split) tiles = std::max(tiles, (uint32_t(k * k) * p.count + 31) / 32);
        uint32_t chunk = 0;
        for (uint32_t c = 32; c <= Pad32(l.cout); c += 32)
            if (HmxFits(tiles, c)) chunk = c;
        if (!chunk) Fail(l.name + ": doesn't fit the HMX budget");

        uint32_t result = kNone;
        for (uint32_t lo = 0; lo < uint32_t(l.cout); lo += chunk) {
            const uint32_t n = std::min(chunk, uint32_t(l.cout) - lo), stride = Pad32(n);
            uint32_t acc = kNone;
            for (size_t j = 0; j < split.size(); ++j) {
                const Part &p = split[j];
                const bool last = j + 1 == split.size();
                // [kh][kw][cin][stride] float, and the same as FP16 HMX tiles.
                const uint32_t K = uint32_t(k * k) * p.count, kp = Pad32(K);
                std::vector<float> w(size_t(K) * stride, 0.f);
                for (uint32_t o = 0; o < n; ++o)
                    for (uint32_t i = 0; i < p.count; ++i)
                        for (int t = 0; t < k * k; ++t) {
                            const size_t src = k == 1 ? size_t(lo + o) * l.cin + p.offset + i
                                                      : (size_t(lo + o) * l.cin + p.offset + i) * 9 + t;
                            w[(size_t(t) * p.count + i) * stride + o] = l.w[src];
                        }
                std::vector<uint16_t> packed(size_t(kp) * stride, 0);
                for (uint32_t nb = 0; nb < stride / 32; ++nb)
                    for (uint32_t kb = 0; kb < kp / 32; ++kb)
                        for (uint32_t r = 0; r < 16; ++r)
                            for (uint32_t col = 0; col < 32; ++col)
                                for (uint32_t s = 0; s < 2; ++s) {
                                    const uint32_t row = kb * 32 + r * 2 + s;
                                    const float v = row < K ? w[size_t(row) * stride + nb * 32 + col] : 0.f;
                                    packed[((((size_t(nb) * (kp / 32) + kb) * 16 + r) * 32 + col) * 2) + s] = ToHalf(v);
                                }
                std::vector<float> bias(stride, 0.f);
                if (j == 0) std::copy(l.bias.begin() + lo, l.bias.begin() + lo + n, bias.begin());
                const bool alone = split.size() == 1;
                const uint32_t out = Add(oh, ow, n);
                const uint32_t pad = uint32_t(k > 1 ? l.pad : 0), st = uint32_t(k > 1 ? l.stride : 1);
                Push(kConv, p.tensor, kNone, out,
                     {uint32_t(k), uint32_t(k), st, st, pad, pad, Emit(w), Emit(bias), alone ? act : kActNone,
                      Emit(packed.data(), packed.size() * 2), kp / 32});
                if (acc == kNone) {
                    acc = out;
                } else {
                    acc = Push(kAdd, acc, out, Add(oh, ow, n), {last ? act : kActNone});
                }
            }
            if (result == kNone) {
                result = acc;
            } else {
                const Tensor a = tensors_[result];
                result = Push(kConcat, result, acc, Add(oh, ow, a.c + n), {2});
            }
        }
        return act == kActRelu6 ? result : Clamp(result, l.lo, l.hi, relu);
    }

    // HX_CONV_U8 (kind 39): int8 weights in [N][G][ky][kx] 1024-byte tiles and 256-byte requant
    // blocks (32 multiplier words + 32 int32 biases per 32 output channels).
    uint32_t ConvU8(uint32_t x, const Layer &l, uint32_t oh, uint32_t ow) {
        if (l.q_w.size() != size_t(l.cout) * l.cin * 9 || l.q_mult.size() != size_t(l.cout) ||
            l.q_bias.size() != size_t(l.cout))
            Fail(l.name + ": missing quantized weights");
        const uint32_t groups = Pad32(uint32_t(l.cin)) / 32;
        const uint32_t blocks = Pad32(uint32_t(l.cout)) / 32;
        std::vector<uint8_t> tiles(size_t(blocks) * groups * 9 * 1024, 0);
        std::vector<uint32_t> table(size_t(blocks) * 64, 15u << 10);
        for (uint32_t b = 0; b < blocks; ++b) std::fill_n(table.begin() + size_t(b) * 64 + 32, 32, 0u);
        for (int o = 0; o < l.cout; ++o) {
            for (int i = 0; i < l.cin; ++i)
                for (int t = 0; t < 9; ++t) {
                    const size_t dst = ((size_t(o / 32) * groups + size_t(i / 32)) * 9 + size_t(t)) * 1024 +
                                       size_t((i % 32) / 4) * 128 + size_t(o % 32) * 4 + size_t(i % 4);
                    tiles[dst] = uint8_t(l.q_w[(size_t(o) * l.cin + i) * 9 + t]);
                }
            // Low 15 bits = positive float16 multiplier, bit 31 = half-step; clear ignored bit 22.
            const uint32_t word = l.q_mult[o] & 0x80007fffu;
            table[size_t(o / 32) * 64 + size_t(o % 32)] = word ? word : (15u << 10);
            table[size_t(o / 32) * 64 + 32 + size_t(o % 32)] = uint32_t(l.q_bias[o]);
        }
        const uint32_t w_off = Emit(tiles.data(), tiles.size());
        const uint32_t t_off = Emit(table.data(), table.size() * 4);
        const uint32_t lo = l.relu ? uint32_t(std::max(0, l.out_zero)) : 0u;
        const uint32_t hi = 255u;
        const uint32_t out = Add(oh, ow, uint32_t(l.cout), 0, kDtypeU8);
        return Push(kConvU8, x, kNone, out,
                    {3u, 3u, uint32_t(l.stride), uint32_t(l.stride), uint32_t(l.pad), uint32_t(l.pad), w_off, t_off,
                     lo | (hi << 8), uint32_t(l.in_zero), 0u});
    }

    // hxfg_writer.write: allocate activations (reusing dead tensors, never aliasing an op's
    // input and output) and lay out the image.
    HxfgInfo Write(const std::vector<uint32_t> &inputs, const std::vector<uint32_t> &outputs, const std::string &prefix) {
        const size_t n = tensors_.size();
        std::vector<int> last(n, -1);
        std::vector<bool> used(n, false);
        for (size_t j = 0; j < ops_.size(); ++j) {
            for (uint32_t i : {ops_[j].x, ops_[j].y})
                if (i != kNone) last[i] = int(j), used[i] = true;
            used[ops_[j].out] = true;
        }
        for (uint32_t i : outputs) last[i] = int(ops_.size()), used[i] = true;
        for (uint32_t i : inputs) used[i] = true;
        for (size_t i = 0; i < n; ++i)
            if (!used[i]) Fail("unused tensor");
        if (n > 1024 || ops_.size() > 1024) Fail("too many tensors or ops for HXFG");

        std::vector<uint32_t> offsets(n, kNone);
        std::map<uint32_t, std::pair<size_t, size_t>> allocated;  // tensor -> (offset, size)
        std::vector<std::pair<size_t, size_t>> free;
        size_t peak = 0;
        auto allocate = [&](uint32_t i) {
            const Tensor &t = tensors_[i];
            const size_t elem_bytes = t.dtype == kDtypeU8 ? 1 : 4;
            const size_t size = Align128(size_t(t.h) * t.w * t.stride * elem_bytes);
            size_t at;
            auto it = std::find_if(free.begin(), free.end(), [&](const std::pair<size_t, size_t> &f) { return f.second >= size; });
            if (it == free.end()) {
                at = peak;
                peak += size;
            } else {
                at = it->first;
                const size_t rest = it->second - size;
                free.erase(it);
                if (rest) free.push_back({at + size, rest});
            }
            allocated[i] = {at, size};
            offsets[i] = uint32_t(at);
        };
        for (uint32_t i : inputs) allocate(i);
        for (size_t j = 0; j < ops_.size(); ++j) {
            for (auto it = allocated.begin(); it != allocated.end();) {
                if (last[it->first] < int(j)) {
                    free.push_back(it->second);
                    it = allocated.erase(it);
                } else {
                    ++it;
                }
            }
            std::sort(free.begin(), free.end());
            std::vector<std::pair<size_t, size_t>> merged;
            for (const auto &f : free) {
                if (!merged.empty() && merged.back().first + merged.back().second == f.first)
                    merged.back().second += f.second;
                else
                    merged.push_back(f);
            }
            free = merged;
            if (offsets[ops_[j].out] == kNone) allocate(ops_[j].out);
        }
        if (peak > 0x1000000) Fail("activations need " + std::to_string(peak) + " bytes, over the 16 MiB arena");

        std::vector<uint32_t> words;
        auto put = [&](uint32_t v) { words.push_back(v); };
        const uint32_t to = 256, oo = to + uint32_t(n) * 32, io = oo + uint32_t(ops_.size()) * 64;
        const uint32_t total = io + uint32_t(inputs.size() + outputs.size()) * 4;
        for (uint32_t v : {0x47465848u, 1u, total, uint32_t(n), uint32_t(ops_.size()), uint32_t(inputs.size()),
                           uint32_t(outputs.size()), uint32_t(peak), uint32_t(pool_.size()), to, oo, io})
            put(v);
        uint8_t digest[32];
        Sha256(pool_.data(), pool_.size(), digest);
        for (int i = 0; i < 8; ++i) {
            uint32_t v;
            std::memcpy(&v, digest + 4 * i, 4);
            put(v);
        }
        words.resize(64, 0);
        for (size_t i = 0; i < n; ++i) {
            const Tensor &t = tensors_[i];
            for (uint32_t v : {offsets[i], t.h, t.w, t.c, t.stride, 0u, 0u, t.dtype}) put(v);
        }
        for (const Op &op : ops_) {
            for (uint32_t v : {op.kind, op.x, op.y, op.z, op.out}) put(v);
            for (uint32_t v : op.p) put(v);
        }
        for (uint32_t i : inputs) put(i);
        for (uint32_t i : outputs) put(i);
        if (words.size() * 4 != total) Fail("internal size mismatch");

        auto save = [&](const std::string &path, const void *data, size_t size) {
            std::ofstream f(path, std::ios::binary | std::ios::trunc);
            if (!f.write(static_cast<const char *>(data), std::streamsize(size)) || !f.flush()) Fail("can't write " + path);
        };
        save(prefix + ".hxfg", words.data(), words.size() * 4);
        save(prefix + ".bin", pool_.data(), pool_.size());
        HxfgInfo info;
        info.ops = ops_.size();
        info.tensors = n;
        info.arena_bytes = peak;
        info.constant_bytes = pool_.size();
        info.constants_sha256 = Sha256Hex(pool_.data(), pool_.size());
        return info;
    }

    static void Sha256(const void *data, size_t size, uint8_t out[32]);

private:
    std::vector<Tensor> tensors_;
    std::vector<Op> ops_;
    std::vector<uint8_t> pool_;
    std::map<std::string, uint32_t> seen_;
};

// ------------------------------------------------------------------ SHA-256 (FIPS 180-4)

void Graph::Sha256(const void *data, size_t size, uint8_t out[32]) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
        0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
        0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
        0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
        0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
        0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
    std::vector<uint8_t> msg(static_cast<const uint8_t *>(data), static_cast<const uint8_t *>(data) + size);
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    const uint64_t bits = uint64_t(size) * 8;
    for (int i = 7; i >= 0; --i) msg.push_back(uint8_t(bits >> (i * 8)));
    for (size_t block = 0; block < msg.size(); block += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = uint32_t(msg[block + 4 * i]) << 24 | uint32_t(msg[block + 4 * i + 1]) << 16 | uint32_t(msg[block + 4 * i + 2]) << 8 |
                   msg[block + 4 * i + 3];
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += hh;
    }
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j < 4; ++j) out[4 * i + j] = uint8_t(h[i] >> (24 - 8 * j));
}

// A ReLU followed by a clamp at hi is ReLU6 on the output scaled by 6/hi; the next layer takes
// hi/6 back into its weights (its zero padding is unchanged). Exact, and it saves a full-size
// copy per layer: without it the activations don't fit the 7 MB VTCM arena that the DSP's FP16
// plan needs (engine.c), and the graph runs in FP32 from DDR, about 50 times slower.
void FoldClamps(std::vector<Layer> &convs) {
    for (size_t l = 0; l + 1 < convs.size(); ++l) {
        Layer &c = convs[l], &next = convs[l + 1];
        if (!(c.lo == 0.f && c.hi > 0.f && c.hi < 1e38f)) Fail(c.name + ": expected a ReLU with an upper clamp");
        const float k = 6.f / c.hi;
        for (float &w : c.w) w *= k;
        for (float &b : c.bias) b *= k;
        for (float &w : next.w) w /= k;
        c.lo = 0.f;
        c.hi = 6.f;
    }
}

uint32_t Out(uint32_t in, int stride, int pad) { return (in + 2 * pad - 3) / stride + 1; }

}  // namespace

std::string Sha256Hex(const void *data, size_t size) {
    uint8_t d[32];
    Graph::Sha256(data, size, d);
    static const char hex[] = "0123456789abcdef";
    std::string s;
    for (uint8_t b : d) s += hex[b >> 4], s += hex[b & 15];
    return s;
}

HxfgInfo WriteHxfg(const Weights &wt, const std::string &prefix) {
    if (wt.convs.size() != 13 || wt.fcs.size() != 6) Fail("unexpected layer count");
    std::vector<Layer> convs = wt.convs;
    FoldClamps(convs);  // all but conv49, which has no ReLU; its input takes conv46's factor
    Graph g;
    // One channel per view, stored compactly (the DSP's compact-input conv; the FP16 plan takes
    // several such inputs when they share a geometry).
    std::vector<uint32_t> views;
    for (int v = 0; v < 4; ++v) views.push_back(g.Add(kViewRows, kViewCols, 1, 1));
    const uint32_t orientation = g.Add(1, 1, 12);

    std::vector<uint32_t> trunk;
    for (uint32_t v = 0; v < 4; ++v) {
        uint32_t x = g.Conv({views[v]}, convs[0], 3, kViewRows - 2, kViewCols - 2, kActRelu6);
        for (int l = 1; l < 7; ++l) {
            const Layer &c = convs[l];
            x = g.Conv({x}, c, 3, Out(g[x].h, c.stride, c.pad), Out(g[x].w, c.stride, c.pad), kActRelu6);
        }
        trunk.push_back(x);
    }
    // conv42 reads the four views as 1024 channels: one conv per view, summed.
    uint32_t x = kNone;
    for (int l = 7; l < 13; ++l) {
        const Layer &c = convs[l];
        const std::vector<uint32_t> parts = l == 7 ? trunk : std::vector<uint32_t>{x};
        const Tensor in = g[parts[0]];
        x = g.Conv(parts, c, 3, Out(in.h, c.stride, c.pad), Out(in.w, c.stride, c.pad), l < 12 ? kActRelu6 : kActNone);
    }
    x = g.Push(kMean, x, kNone, g.Add(1, 1, 256), {});
    x = g.Push(kConcat, x, orientation, g.Add(1, 1, 268), {2});
    x = g.Clamp(x, wt.head_lo, wt.head_hi, false);
    const uint32_t h1 = g.Conv({x}, wt.fcs[0], 1, 1, 1, kActRelu);
    const uint32_t h2 = g.Conv({h1}, wt.fcs[1], 1, 1, 1, kActRelu);
    const uint32_t h3 = g.Conv({h2}, wt.fcs[2], 1, 1, 1, kActRelu);
    uint32_t z = g.Conv({h3}, wt.fcs[3], 1, 1, 1, kActNone);
    const uint32_t p1 = g.Conv({h2}, wt.fcs[4], 1, 1, 1, kActRelu);
    const uint32_t points = g.Conv({p1}, wt.fcs[5], 1, 1, 1, kActNone);
    z = g.Binary(z, kBinMul, wt.stdev_scale);
    z = g.Binary(z, kBinAdd, wt.stdev_offset);
    z = g.Push(kLogistic, z, kNone, g.Add(1, 1, 42), {});
    z = g.Binary(z, kBinMul, wt.stdev_mul);
    const uint32_t stdev = g.Binary(z, kBinAdd, wt.stdev_add);
    return g.Write({views[0], views[1], views[2], views[3], orientation}, {points, stdev}, prefix);
}

HxfgInfo WriteGuestU8Hxfg(const Weights &wt, int layers, const std::string &prefix) {
    if (wt.convs.size() != 13) Fail("unexpected layer count");
    if (layers != 7 && layers != 9) Fail("guest INT8 split must be 7 (conv34..40) or 9 (conv34..43)");
    Graph g;
    std::vector<uint32_t> views, trunk;
    for (int v = 0; v < 4; ++v) {
        const uint32_t in = g.Add(kViewRows, kViewCols, 1, 1, kDtypeU8);
        views.push_back(in);
        uint32_t x = g.ConvU8(in, wt.convs[0], kViewRows - 2, kViewCols - 2);
        for (int l = 1; l < 7; ++l) {
            const Layer &c = wt.convs[l];
            x = g.ConvU8(x, c, Out(g[x].h, c.stride, c.pad), Out(g[x].w, c.stride, c.pad));
        }
        trunk.push_back(x);
    }
    // Concatenate the four 16x20x256 view outputs along C into 16x20x1024 (all channels multiples of 32).
    uint32_t c01 = g.Push(kConcat, trunk[0], trunk[1], g.Add(16, 20, 512, 0, kDtypeU8), {2});
    uint32_t c23 = g.Push(kConcat, trunk[2], trunk[3], g.Add(16, 20, 512, 0, kDtypeU8), {2});
    uint32_t x = g.Push(kConcat, c01, c23, g.Add(16, 20, 1024, 0, kDtypeU8), {2});
    for (int l = 7; l < layers; ++l) {
        const Layer &c = wt.convs[l];
        x = g.ConvU8(x, c, Out(g[x].h, c.stride, c.pad), Out(g[x].w, c.stride, c.pad));
    }
    return g.Write(views, {x}, prefix);
}

}  // namespace evpr
