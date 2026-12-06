// Dumps every frame XRService's IR tracking cameras finish, without opening /dev/video*.
// Duplicates XRService's V4L2 and DMA-BUF descriptors with pidfd_getfd, so it needs
// kernel.yama.ptrace_scope=0 or to run as an ancestor of XRService (vrserver).
//
// usage: ir_capture OUTDIR [SECONDS]
// Writes OUTDIR/<cam>-<seq>.pgm and OUTDIR/frames.csv (cam,seq,ts_ns,mean,max,bright).
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define W 1056
#define H 1024

struct cam {
    const char *node, *name;
    int fd;
    uint32_t stride;
    int64_t last_ts;
};

static int pidfd;

static int find_xrservice(void) {
    DIR *d = opendir("/proc");
    struct dirent *e;
    int found = 0;
    while (!found && (e = readdir(d))) {
        char path[64], comm[64] = {0};
        snprintf(path, sizeof path, "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        size_t n = fread(comm, 1, sizeof comm - 1, f);
        fclose(f);
        if (n && strstr(comm, "XRService")) found = atoi(e->d_name);
    }
    closedir(d);
    return found;
}

static int query(int fd, uint32_t i, struct v4l2_buffer *b, struct v4l2_plane *pl) {
    memset(b, 0, sizeof *b);
    memset(pl, 0, sizeof(*pl) * VIDEO_MAX_PLANES);
    b->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    b->memory = V4L2_MEMORY_DMABUF;
    b->index = i;
    b->m.planes = pl;
    b->length = VIDEO_MAX_PLANES;
    return ioctl(fd, VIDIOC_QUERYBUF, b) == 0;
}

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ll + t.tv_nsec;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s OUTDIR [SECONDS]\n", argv[0]);
        return 2;
    }
    const char *out = argv[1];
    double seconds = argc > 2 ? atof(argv[2]) : 1.0;
    mkdir(out, 0755);
    int pid = find_xrservice();
    if (!pid) { fprintf(stderr, "no XRService\n"); return 1; }
    pidfd = syscall(SYS_pidfd_open, pid, 0);
    struct cam cams[2] = {{"/dev/video13", "left", -1, W, 0}, {"/dev/video9", "right", -1, W, 0}};
    char dir[64];
    snprintf(dir, sizeof dir, "/proc/%d/fd", pid);
    DIR *d = opendir(dir);
    struct dirent *e;
    while ((e = readdir(d))) {
        char link[300], target[256] = {0};
        snprintf(link, sizeof link, "%s/%s", dir, e->d_name);
        if (readlink(link, target, sizeof target - 1) <= 0) continue;
        for (int c = 0; c < 2; c++)
            if (!strcmp(target, cams[c].node) && cams[c].fd < 0)
                cams[c].fd = syscall(SYS_pidfd_getfd, pidfd, atoi(e->d_name), 0);
    }
    closedir(d);
    for (int c = 0; c < 2; c++) {
        if (cams[c].fd < 0) { fprintf(stderr, "no fd for %s: %s\n", cams[c].node, strerror(errno)); return 1; }
        struct v4l2_format fmt = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE};
        if (!ioctl(cams[c].fd, VIDIOC_G_FMT, &fmt) && fmt.fmt.pix_mp.plane_fmt[0].bytesperline >= W)
            cams[c].stride = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
        struct v4l2_buffer b;
        struct v4l2_plane pl[VIDEO_MAX_PLANES];
        for (uint32_t i = 0; i < VIDEO_MAX_FRAME && query(cams[c].fd, i, &b, pl); i++) {
            int64_t ts = b.timestamp.tv_sec * 1000000000ll + b.timestamp.tv_usec * 1000ll;
            if (ts > cams[c].last_ts) cams[c].last_ts = ts;
        }
    }
    char csv[512];
    snprintf(csv, sizeof csv, "%s/frames.csv", out);
    FILE *log = fopen(csv, "w");
    fprintf(log, "cam,seq,ts_ns,mean,max,bright\n");
    static uint8_t px[W * H];
    int64_t end = now_ns() + (int64_t)(seconds * 1e9);
    int frames = 0;
    while (now_ns() < end) {
        for (int c = 0; c < 2; c++) {
            struct v4l2_buffer b;
            struct v4l2_plane pl[VIDEO_MAX_PLANES];
            for (uint32_t i = 0; i < VIDEO_MAX_FRAME && query(cams[c].fd, i, &b, pl); i++) {
                if (!b.timestamp.tv_sec || (b.flags & V4L2_BUF_FLAG_QUEUED)) continue;
                int64_t ts = b.timestamp.tv_sec * 1000000000ll + b.timestamp.tv_usec * 1000ll;
                if (ts <= cams[c].last_ts) continue;
                uint32_t seq = b.sequence;
                int bfd = syscall(SYS_pidfd_getfd, pidfd, pl[0].m.fd, 0);
                if (bfd < 0) continue;
                off_t size = lseek(bfd, 0, SEEK_END);
                const uint8_t *m = mmap(NULL, size, PROT_READ, MAP_SHARED, bfd, 0);
                close(bfd);
                if (m == MAP_FAILED) continue;
                const uint8_t *src = m + pl[0].data_offset;
                for (int y = 0; y < H; y++) memcpy(px + y * W, src + (size_t)cams[c].stride * y, W);
                munmap((void *)m, size);
                struct v4l2_buffer b2;
                struct v4l2_plane pl2[VIDEO_MAX_PLANES];
                if (!query(cams[c].fd, i, &b2, pl2) || b2.sequence != seq || (b2.flags & V4L2_BUF_FLAG_QUEUED))
                    continue;  // overwritten while copying
                cams[c].last_ts = ts;
                uint64_t sum = 0;
                int max = 0, bright = 0;
                for (int k = 0; k < W * H; k++) {
                    sum += px[k];
                    if (px[k] > max) max = px[k];
                    bright += px[k] > 128;
                }
                fprintf(log, "%s,%u,%lld,%.2f,%d,%d\n", cams[c].name, seq, (long long)ts, (double)sum / (W * H), max, bright);
                char path[512];
                snprintf(path, sizeof path, "%s/%s-%06u.pgm", out, cams[c].name, seq);
                FILE *f = fopen(path, "wb");
                fprintf(f, "P5\n%d %d\n255\n", W, H);
                fwrite(px, 1, sizeof px, f);
                fclose(f);
                frames++;
            }
        }
        usleep(1000);
    }
    fclose(log);
    fprintf(stderr, "%d frames\n", frames);
    return 0;
}
