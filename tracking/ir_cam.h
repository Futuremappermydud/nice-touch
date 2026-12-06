// Read-only access to XRService's IR tracking cameras without opening /dev/video*.
// Duplicates XRService's V4L2 and DMA-BUF descriptors with pidfd_getfd, which needs
// kernel.yama.ptrace_scope=0 or a caller that is an ancestor of XRService (vrserver).
#pragma once
#include <stdint.h>

#define IR_W 1056
#define IR_H 1024
#define IR_CAMS 2  // 0 = left (/dev/video13), 1 = right (/dev/video9)

struct ir_frame {
    int cam;
    uint32_t seq;
    int64_t ts_ns;  // V4L2 timestamp, CLOCK_MONOTONIC
    float mean;     // sampled every 16th pixel in both directions
    uint8_t *px;    // IR_W * IR_H, owned by the caller
};

int ir_open(void);  // 0 on success, else prints the reason
// Copies the next finished frame not returned before, from either camera.
// Returns 1 with a frame, 0 if none is ready.
int ir_next(struct ir_frame *out);
int64_t ir_now_ns(void);
