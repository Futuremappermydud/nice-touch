// Runs EVPR on the Frame's CDSP through Hexecutor's broker (hexecutord) over its HXB1 Unix
// socket protocol, with no compile-time dependency on frame-spatial-runtime.
//
// Negotiates broker mode automatically via HELLO + STATUS:
//   - guest / reference mode: registers an INT8 (HX_CONV_U8) backbone (tries conv34..43 at
//     5.17 MB first, falls back to conv34..40 at 1.59 MB if the guest DMA pool is shared)
//     and runs the tiny remaining tail on CPU. Returns std::nullopt on Status::busy.
//   - exclusive mode: registers the full FP16 graph (WriteHxfg).
#pragma once

#include "evpr.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace evpr {

// Returns HEXECUTORD_SOCKET if set and a socket, else /run/hexecutor/hexecutord.sock if present.
std::string DefaultBrokerSocket();

class NpuModel {
public:
    // Writes graph files under `graph` prefix from `model` and registers them with the broker
    // listening on `socket`. `guest_layers`: 0 = auto (exclusive -> full FP16; guest/reference ->
    // try 9 [conv34..43], then 7 [conv34..40]), or explicitly 7 / 9 to force an INT8 split.
    NpuModel(Model &model, const std::string &socket, const std::string &graph, int guest_layers = 0);
    ~NpuModel();
    NpuModel(const NpuModel &) = delete;
    NpuModel &operator=(const NpuModel &) = delete;

    // Runs one frame; returns std::nullopt when guest mode reports busy / replaced / expired.
    std::optional<std::array<Pose, 2>> TryRun(const Inputs &in, Timing *timing = nullptr);
    // Convenience wrapper that throws on busy / error (for benchmarks).
    std::array<Pose, 2> Run(const Inputs &in, Timing *timing = nullptr);

    // Human-readable active mode (e.g. "guest-u8-conv43", "guest-u8-conv40", "exclusive-fp16").
    std::string mode_name() const;
    int split_layers() const;  // 0 for full FP16, 7 or 9 for INT8 guest split
    uint64_t busy_count() const;
    // The broker's own measure of the last ok run: queueing, run and DSP time (ms).
    double queue_ms() const, run_ms() const, dsp_ms() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace evpr
