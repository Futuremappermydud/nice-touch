// Finds the Touch Plus IR LED pulses in the Frame's tracking cameras.
//
//   ir_sweep watch SECONDS             print blobs in every frame
//   ir_sweep sweep START STEP COUNT    step the LED phase once per left frame pair
//   ir_sweep dump DIR SECONDS          save every frame as PGM
//
// The phase is the beacon timestamp adjustment in µs, written to PHASE_FILE for
// service/nice_touch_service.py to pass to Roy. Output is CSV on stdout.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ir_cam.h"

#define PHASE_FILE "/dev/shm/nice-touch-right-phase"
#define THRESH 48
#define MAX_BLOBS 64

struct blob {
    float x, y;
    int area, peak;
};

static uint8_t px[IR_W * IR_H];
static uint8_t seen[IR_W * IR_H];
static int stack[IR_W * IR_H];

static int find_blobs(const uint8_t *img, struct blob *out, int max) {
    memset(seen, 0, sizeof seen);
    int n = 0;
    for (int i = 0; i < IR_W * IR_H; i++) {
        if (img[i] < THRESH || seen[i]) continue;
        int sp = 0, area = 0, peak = 0;
        double sx = 0, sy = 0, sw = 0;
        stack[sp++] = i;
        seen[i] = 1;
        while (sp) {
            int p = stack[--sp], x = p % IR_W, y = p / IR_W;
            double w = img[p] - THRESH + 1;
            sx += w * x, sy += w * y, sw += w;
            area++;
            if (img[p] > peak) peak = img[p];
            int nb[4] = {x > 0 ? p - 1 : -1, x < IR_W - 1 ? p + 1 : -1, y > 0 ? p - IR_W : -1,
                         y < IR_H - 1 ? p + IR_W : -1};
            for (int k = 0; k < 4; k++)
                if (nb[k] >= 0 && !seen[nb[k]] && img[nb[k]] >= THRESH) {
                    seen[nb[k]] = 1;
                    stack[sp++] = nb[k];
                }
        }
        if (n < max) out[n++] = (struct blob){(float)(sx / sw), (float)(sy / sw), area, peak};
    }
    return n;
}

static void write_phase(int us) {
    FILE *f = fopen(PHASE_FILE ".tmp", "w");
    if (!f) return;
    fprintf(f, "%d\n", us);
    fclose(f);
    rename(PHASE_FILE ".tmp", PHASE_FILE);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: ir_sweep watch SECONDS | sweep START STEP COUNT | dump DIR SECONDS\n");
        return 2;
    }
    const char *mode = argv[1];
    int sweep = !strcmp(mode, "sweep"), dump = !strcmp(mode, "dump");
    double seconds = dump ? atof(argv[3]) : sweep ? 1e9 : atof(argv[2]);
    int start = sweep ? atoi(argv[2]) : 0, step = sweep && argc > 3 ? atoi(argv[3]) : 0;
    int count = sweep && argc > 4 ? atoi(argv[4]) : 0;
    if (dump) mkdir(argv[2], 0755);
    if (ir_open()) return 1;
    int phase = start, k = 0;
    if (sweep) write_phase(phase);
    float prev_mean[IR_CAMS] = {0};
    struct ir_frame f = {.px = px};
    struct blob blobs[MAX_BLOBS];
    printf("phase,cam,seq,ts_ns,mean,kind,blobs,x,y,area,peak\n");
    int64_t end = ir_now_ns() + (int64_t)(seconds * 1e9);
    while (ir_now_ns() < end) {
        if (!ir_next(&f)) {
            usleep(500);
            continue;
        }
        // XRService alternates a long exposure with a short one 8.4 ms later.
        char kind = f.mean > 1.5f * prev_mean[f.cam] + 0.5f ? 'L' : f.mean * 1.5f + 0.5f < prev_mean[f.cam] ? 'S' : '?';
        prev_mean[f.cam] = f.mean;
        int n = find_blobs(px, blobs, MAX_BLOBS);
        int best = 0;
        for (int i = 1; i < n; i++)
            if (blobs[i].area > blobs[best].area) best = i;
        printf("%d,%d,%u,%lld,%.1f,%c,%d,%.1f,%.1f,%d,%d\n", phase, f.cam, f.seq, (long long)f.ts_ns, f.mean, kind,
               n, n ? blobs[best].x : 0, n ? blobs[best].y : 0, n ? blobs[best].area : 0, n ? blobs[best].peak : 0);
        if (dump) {
            char path[512];
            snprintf(path, sizeof path, "%s/%d-%06u-%c.pgm", argv[2], f.cam, f.seq, kind);
            FILE *o = fopen(path, "wb");
            fprintf(o, "P5\n%d %d\n255\n", IR_W, IR_H);
            fwrite(px, 1, sizeof px, o);
            fclose(o);
        }
        if (sweep && f.cam == 0 && kind == 'S') {
            if (++k >= count) break;
            phase = start + k * step;
            write_phase(phase);
        }
        fflush(stdout);
    }
    return 0;
}
