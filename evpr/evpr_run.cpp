// Runs the EVPR model once or repeatedly and prints what it predicts.
//
//   evpr-run MODEL.ptl                       a synthetic scene, to check the model loads and runs
//   evpr-run MODEL.ptl G0.pgm G1.pgm C0.pgm C1.pgm   two 640x512 and two 640x480 8-bit PGMs
//   options: --bench N  --threads N  --report  --mirror  --no-stem-mirror  --s2-plain MASK
//            --canyon-top ROWS  --views 2013  --orientation L0..L5,R0..R5
//
// For Hexecutor (the Frame's CDSP runtime; see docs/evpr.md):
//   --hxfg PREFIX        write the exclusive FP16 graph as PREFIX.hxfg and PREFIX.bin, then stop
//   --hxfg-u8 PREFIX     write the INT8 guest graph (conv34..43, or conv34..40 with --guest-layers 7)
//   --guest-layers 7|9   force INT8 guest split (7 = conv34..40, 9 = conv34..43; default auto)
//   --dump PREFIX        also write the network's inputs, PREFIX0-3.f32 (views) and PREFIX4.f32
//                        (orientation), as hexecutor_tensor_run takes them
//   --npu SOCKET         run through hexecutord at SOCKET (speaks HXB1 directly; auto-negotiates
//                        INT8 guest mode or FP16 exclusive mode), then once on the CPU to compare
//   --batch LIST         one run per line of LIST: "G0.pgm G1.pgm C0.pgm C1.pgm o0 .. o11"; prints
//                        one line per run: the 42 points, then the 42 deviations
//   --compare PREFIX     read hexecutor_tensor_run's PREFIX0.f32 (points) and PREFIX1.f32 (stdev)
//                        and compare them with the CPU run
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <iomanip>
#include <stdexcept>
#include <string>
#include <vector>

#include "evpr.h"
#include "hxfg.h"
#include "npu.h"

namespace {

std::vector<uint8_t> ReadPgm(const char *path, int width, int height) {
    std::ifstream f(path, std::ios::binary);
    std::string magic;
    int w = 0, h = 0, max = 0;
    f >> magic >> w >> h >> max;
    f.get();
    if (!f || magic != "P5" || max != 255) throw std::runtime_error(std::string(path) + ": not an 8-bit binary PGM");
    if (w != width || h != height)
        throw std::runtime_error(std::string(path) + ": " + std::to_string(w) + "x" + std::to_string(h) + ", expected " +
                                 std::to_string(width) + "x" + std::to_string(height));
    std::vector<uint8_t> img(size_t(w) * h);
    f.read(reinterpret_cast<char *>(img.data()), img.size());
    if (!f) throw std::runtime_error(std::string(path) + ": truncated");
    return img;
}

// Dark noise with a few bright blobs, like an IR tracking frame.
std::vector<uint8_t> Synthetic(int width, int height, unsigned seed) {
    std::vector<uint8_t> img(size_t(width) * height);
    for (auto &p : img) {
        seed = seed * 1103515245 + 12345;
        p = uint8_t(8 + (seed >> 16) % 12);
    }
    for (int n = 0; n < 6; ++n) {
        seed = seed * 1103515245 + 12345;
        const int cx = 200 + (seed >> 8) % 240, cy = 150 + (seed >> 20) % 200;
        for (int y = -6; y <= 6; ++y)
            for (int x = -6; x <= 6; ++x)
                if (x * x + y * y <= 36) img[size_t(cy + y) * width + cx + x] = 230;
    }
    return img;
}

void Save(const std::string &path, const float *data, size_t count) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.write(reinterpret_cast<const char *>(data), std::streamsize(count * 4)) || !f.flush())
        throw std::runtime_error("can't write " + path);
}

std::vector<float> Load(const std::string &path, size_t count) {
    std::ifstream f(path, std::ios::binary);
    std::vector<float> v(count);
    if (!f.read(reinterpret_cast<char *>(v.data()), std::streamsize(count * 4)) || f.get() != EOF)
        throw std::runtime_error(path + ": expected " + std::to_string(count) + " floats");
    return v;
}

void Print(const char *hand, const evpr::Pose &p) {
    printf("%s: position %+.3f %+.3f %+.3f m, fit rms %.1f mm\n", hand, p.translation[0], p.translation[1], p.translation[2],
           p.rms * 1000);
    for (int i = 0; i < 7; ++i)
        printf("  point %d  %+.3f %+.3f %+.3f   stdev %.3f %.3f %.3f\n", i, p.points[i][0], p.points[i][1], p.points[i][2],
               p.stdev[i][0], p.stdev[i][1], p.stdev[i][2]);
}

}  // namespace

int main(int argc, char **argv) {
    evpr::Layout layout;
    int bench = 1, threads = 0, guest_layers = 0;
    bool report = false;
    float orientation[2][6] = {{1, 0, 0, 0, 1, 0}, {1, 0, 0, 0, 1, 0}};
    std::vector<const char *> files;
    std::string hxfg, hxfg_u8, dump, compare, npu, graph, batch;
    try {
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            auto next = [&]() -> const char * {
                if (i + 1 >= argc) throw std::runtime_error(a + " needs a value");
                return argv[++i];
            };
            if (a == "--bench") bench = std::max(1, atoi(next()));
            else if (a == "--threads") threads = atoi(next());
            else if (a == "--report") report = true;
            else if (a == "--hxfg") hxfg = next();
            else if (a == "--hxfg-u8") hxfg_u8 = next();
            else if (a == "--guest-layers") guest_layers = atoi(next());
            else if (a == "--dump") dump = next();
            else if (a == "--compare") compare = next();
            else if (a == "--npu") npu = next();
            else if (a == "--graph") graph = next();
            else if (a == "--batch") batch = next();
            else if (a == "--mirror") layout.mirror = true;
            else if (a == "--stem-mirror") layout.stem_mirror = true;
            else if (a == "--no-stem-mirror") layout.stem_mirror = false;
            else if (a == "--s2-plain") layout.s2_plain = unsigned(strtoul(next(), nullptr, 0));
            else if (a == "--canyon-top") layout.canyon_top = atoi(next());
            else if (a == "--views") {
                const char *v = next();
                if (strlen(v) != 4) throw std::runtime_error("--views takes four digits");
                for (int k = 0; k < 4; ++k) layout.views[k] = v[k] - '0';
            } else if (a == "--orientation") {
                float o[12];
                if (sscanf(next(), "%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%f", o, o + 1, o + 2, o + 3, o + 4, o + 5, o + 6, o + 7, o + 8,
                           o + 9, o + 10, o + 11) != 12)
                    throw std::runtime_error("--orientation takes 12 comma-separated numbers");
                std::memcpy(orientation, o, sizeof o);
            } else files.push_back(argv[i]);
        }
        if (!batch.empty()) {
            if (files.size() != 1) throw std::runtime_error("--batch takes only MODEL.ptl");
            evpr::Model model(files[0], layout, threads);
            std::ifstream list(batch);
            if (!list) throw std::runtime_error("cannot open " + batch);
            std::string line, g0, g1, c0, c1;
            while (std::getline(list, line)) {
                std::istringstream row(line);
                if (!(row >> std::quoted(g0) >> std::quoted(g1) >> std::quoted(c0) >> std::quoted(c1)))
                    throw std::runtime_error(batch + ": a line needs four image paths");
                evpr::Inputs in{};
                std::vector<uint8_t> img[4] = {ReadPgm(g0.c_str(), 640, 512), ReadPgm(g1.c_str(), 640, 512),
                                               ReadPgm(c0.c_str(), 640, 480), ReadPgm(c1.c_str(), 640, 480)};
                for (int k = 0; k < 2; ++k) in.glacier[k] = img[k].data(), in.canyon[k] = img[2 + k].data();
                for (int k = 0; k < 12; ++k)
                    if (!(row >> in.orientation[k / 6][k % 6])) throw std::runtime_error(batch + ": a line needs 12 orientation values");
                if (!(row >> std::ws).eof()) throw std::runtime_error(batch + ": extra fields");
                const std::array<evpr::Pose, 2> poses = model.Run(in);
                for (int h = 0; h < 2; ++h)
                    for (int p = 0; p < 7; ++p)
                        for (int k = 0; k < 3; ++k) printf("%.5f ", poses[h].points[p][k]);
                for (int h = 0; h < 2; ++h)
                    for (int p = 0; p < 7; ++p)
                        for (int k = 0; k < 3; ++k) printf("%.5f ", poses[h].stdev[p][k]);
                printf("\n");
            }
            return 0;
        }
        if (files.size() != 1 && files.size() != 5) {
            fprintf(stderr, "usage: %s MODEL.ptl [GLACIER0.pgm GLACIER1.pgm CANYON0.pgm CANYON1.pgm] [options]\n", argv[0]);
            return 2;
        }
        std::vector<uint8_t> img[4];
        if (files.size() == 5) {
            for (int k = 0; k < 4; ++k) img[k] = ReadPgm(files[1 + k], 640, k < 2 ? 512 : 480);
        } else {
            for (int k = 0; k < 4; ++k) img[k] = Synthetic(640, k < 2 ? 512 : 480, 7 + k);
        }
        evpr::Model model(files[0], layout, threads);
        if (report) fputs(model.Report().c_str(), stdout);
        if (!hxfg.empty()) {
            const evpr::HxfgInfo info = evpr::WriteHxfg(model.Export(), hxfg);
            printf("%s.hxfg: %zu ops, %zu tensors, %.1f MiB of activations\n%s.bin: %.1f MiB, sha256 %s\n", hxfg.c_str(), info.ops,
                   info.tensors, info.arena_bytes / 1048576.0, hxfg.c_str(), info.constant_bytes / 1048576.0,
                   info.constants_sha256.c_str());
            return 0;
        }
        if (!hxfg_u8.empty()) {
            const int layers = guest_layers ? guest_layers : 9;
            const evpr::HxfgInfo info = evpr::WriteGuestU8Hxfg(model.Export(), layers, hxfg_u8);
            printf("%s.hxfg: %zu ops, %zu tensors, %.2f MiB of activations (INT8 conv34..%d)\n%s.bin: %.2f MiB, sha256 %s\n",
                   hxfg_u8.c_str(), info.ops, info.tensors, info.arena_bytes / 1048576.0, layers == 9 ? 43 : 40,
                   hxfg_u8.c_str(), info.constant_bytes / 1048576.0, info.constants_sha256.c_str());
            return 0;
        }
        evpr::Inputs in{};
        in.glacier[0] = img[0].data();
        in.glacier[1] = img[1].data();
        in.canyon[0] = img[2].data();
        in.canyon[1] = img[3].data();
        std::memcpy(in.orientation, orientation, sizeof orientation);
        std::array<evpr::Pose, 2> poses{};
        double best = 1e9, sum = 0;
        std::unique_ptr<evpr::NpuModel> dsp;
        if (!npu.empty()) {
            if (graph.empty()) {
                const std::string m = files[0];
                const size_t slash = m.find_last_of('/');
                graph = (slash == std::string::npos ? std::string(".") : m.substr(0, slash)) + "/evpr-hxfg";
            }
            dsp.reset(new evpr::NpuModel(model, npu, graph, guest_layers));
            printf("broker mode: %s\n", dsp->mode_name().c_str());
        }
        int completed = 0;
        for (int n = 0; n < bench; ++n) {
            evpr::Timing t;
            if (dsp) {
                auto res = dsp->TryRun(in, &t);
                if (!res) continue;
                poses = *res;
                if (completed == 0 || n + 1 == bench)
                    printf("CDSP run %d: queue %.2f ms, run %.2f ms, DSP %.2f ms\n", n, dsp->queue_ms(), dsp->run_ms(), dsp->dsp_ms());
            } else {
                poses = model.Run(in, &t);
            }
            best = std::min(best, t.total_ms);
            sum += t.total_ms;
            if (completed == 0) printf("first run %.1f ms (backbone %.1f, head %.2f)\n", t.total_ms, t.backbone_ms, t.head_ms);
            ++completed;
        }
        if (!completed) throw std::runtime_error("no CDSP runs completed (all busy)");
        if (bench > 1)
            printf("%d/%d runs: mean %.1f ms, best %.1f ms (busy %llu)\n", completed, bench, sum / completed, best,
                   (unsigned long long)(dsp ? dsp->busy_count() : 0));
        Print("left ", poses[0]);
        Print("right", poses[1]);
        if (dsp) {
            const std::array<evpr::Pose, 2> cpu = model.Run(in);
            float dp = 0, ds = 0;
            for (int h = 0; h < 2; ++h)
                for (int p = 0; p < 7; ++p)
                    for (int k = 0; k < 3; ++k) {
                        dp = std::max(dp, std::fabs(cpu[h].points[p][k] - poses[h].points[p][k]));
                        ds = std::max(ds, std::fabs(cpu[h].stdev[p][k] - poses[h].stdev[p][k]));
                    }
            printf("largest difference from the CPU: points %.2f mm, stdev %.2f mm\n", dp * 1000, ds * 1000);
        }
        if (!dump.empty()) {
            evpr::Prepared prepared;
            model.Prepare(in, prepared);
            const size_t view = size_t(evpr::kViewRows) * evpr::kViewCols;
            for (int v = 0; v < 4; ++v) Save(dump + std::to_string(v) + ".f32", &prepared.views[v * view], view);
            Save(dump + "4.f32", prepared.orientation, 12);
        }
        if (!compare.empty()) {
            const std::vector<float> points = Load(compare + "0.f32", 42), stdev = Load(compare + "1.f32", 42);
            float dp = 0, ds = 0;
            for (int i = 0; i < 42; ++i) {
                dp = std::max(dp, std::fabs(points[i] - poses[i / 21].points[i % 21 / 3][i % 3]));
                ds = std::max(ds, std::fabs(stdev[i] - poses[i / 21].stdev[i % 21 / 3][i % 3]));
            }
            const std::array<evpr::Pose, 2> other = evpr::Model::Finish(points.data(), stdev.data());
            printf("\n%s: largest difference from the CPU: points %.2f mm, stdev %.2f mm\n", compare.c_str(), dp * 1000, ds * 1000);
            Print("left ", other[0]);
            Print("right", other[1]);
        }
    } catch (const std::exception &e) {
        fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
