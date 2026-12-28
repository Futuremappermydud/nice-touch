// Writes the decoded EVPR network as an HXFG v1 graph for Hexecutor, the Frame's CDSP runtime
// (frame-spatial-runtime, hexecutor/native/tensor/graph.h). The graph is made on the user's
// own machine from their own model.ptl, like the CPU engine: Meta's weights are never shipped.
//
// Graph inputs (float32, dense HWC):
//   0-3  views        [130, 162, 1]  Model::Prepare's views, in order
//   4    orientation  [1, 1, 12]
// Outputs:
//   0    points       [1, 1, 42]     hand, point, axis
//   1    stdev        [1, 1, 42]
// Model::Finish turns the outputs into poses.
#pragma once

#include "evpr.h"

#include <string>

namespace evpr {

struct HxfgInfo {
    size_t ops = 0, tensors = 0, arena_bytes = 0, constant_bytes = 0;
    std::string constants_sha256;
};

// Writes PREFIX.hxfg (the graph) and PREFIX.bin (its constants) for exclusive FP16 mode.
HxfgInfo WriteHxfg(const Weights &weights, const std::string &prefix);

// Writes an INT8 (HX_CONV_U8) guest-mode graph for the first `layers` convs:
//   layers == 9: conv34..43 (98.9% of MACs, ~5.17 MB guest pool, output [8, 10, 300] uint8)
//   layers == 7: conv34..40 (91.4% of MACs, ~1.59 MB guest pool, output [16, 20, 1024] uint8)
// Inputs 0-3 are raw uint8 [130, 162, 1] views from Model::PrepareU8.
HxfgInfo WriteGuestU8Hxfg(const Weights &weights, int layers, const std::string &prefix);

// SHA-256 of a buffer, lower-case hex. HXFG checks its constants with it.
std::string Sha256Hex(const void *data, size_t size);

}  // namespace evpr
