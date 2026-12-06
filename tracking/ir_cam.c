#define _GNU_SOURCE
#include "ir_cam.h"

#include <dirent.h>
#include <errno.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MAX_MAPS 32

struct map {
    ino_t ino;
    const uint8_t *data;
    size_t size;
};

static struct cam {
    const char *node;
    int fd;
    uint32_t stride;
    int64_t last_ts;
    struct map maps[MAX_MAPS];
    int nmaps;
} cams[IR_CAMS] = {{"/dev/video13", -1, IR_W, 0, {{0}}, 0}, {"/dev/video9", -1, IR_W, 0, {{0}}, 0}};
static int pidfd = -1;

int64_t ir_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ll + t.tv_nsec;
}

static int find_xrservice(void) {
    DIR *d = opendir("/proc");
    struct dirent *e;
    int found = 0;
    while (!found && (e = readdir(d))) {
        char path[64], cmd[64] = {0};
        snprintf(path, sizeof path, "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        size_t n = fread(cmd, 1, sizeof cmd - 1, f);
        fclose(f);
        if (n && !strncmp(cmd, "XRService", 9)) found = atoi(e->d_name);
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

static const uint8_t *map_buffer(struct cam *c, int xrfd, size_t *size) {
    int bfd = syscall(SYS_pidfd_getfd, pidfd, xrfd, 0);
    if (bfd < 0) return NULL;
    struct stat st;
    fstat(bfd, &st);
    for (int i = 0; i < c->nmaps; i++)
        if (c->maps[i].ino == st.st_ino) {
            close(bfd);
            *size = c->maps[i].size;
            return c->maps[i].data;
        }
    off_t end = lseek(bfd, 0, SEEK_END);
    const uint8_t *m = mmap(NULL, end, PROT_READ, MAP_SHARED, bfd, 0);
    close(bfd);
    if (m == MAP_FAILED) return NULL;
    if (c->nmaps == MAX_MAPS) {  // XRService restarted its stream repeatedly
        for (int i = 0; i < c->nmaps; i++) munmap((void *)c->maps[i].data, c->maps[i].size);
        c->nmaps = 0;
    }
    c->maps[c->nmaps++] = (struct map){st.st_ino, m, (size_t)end};
    *size = end;
    return m;
}

int ir_open(void) {
    int pid = find_xrservice();
    if (!pid) {
        fprintf(stderr, "no XRService\n");
        return -1;
    }
    pidfd = syscall(SYS_pidfd_open, pid, 0);
    char dir[64];
    snprintf(dir, sizeof dir, "/proc/%d/fd", pid);
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char link[300], target[256] = {0};
        snprintf(link, sizeof link, "%s/%s", dir, e->d_name);
        if (readlink(link, target, sizeof target - 1) <= 0) continue;
        for (int c = 0; c < IR_CAMS; c++)
            if (!strcmp(target, cams[c].node) && cams[c].fd < 0)
                cams[c].fd = syscall(SYS_pidfd_getfd, pidfd, atoi(e->d_name), 0);
    }
    if (d) closedir(d);
    for (int c = 0; c < IR_CAMS; c++) {
        if (cams[c].fd < 0) {
            fprintf(stderr, "cannot duplicate %s from XRService: %s (ptrace_scope must be 0)\n", cams[c].node,
                    strerror(errno));
            return -1;
        }
        struct v4l2_format fmt = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE};
        if (!ioctl(cams[c].fd, VIDIOC_G_FMT, &fmt) && fmt.fmt.pix_mp.plane_fmt[0].bytesperline >= IR_W)
            cams[c].stride = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
        struct v4l2_buffer b;
        struct v4l2_plane pl[VIDEO_MAX_PLANES];
        for (uint32_t i = 0; i < VIDEO_MAX_FRAME && query(cams[c].fd, i, &b, pl); i++) {
            int64_t ts = b.timestamp.tv_sec * 1000000000ll + b.timestamp.tv_usec * 1000ll;
            if (ts > cams[c].last_ts) cams[c].last_ts = ts;
        }
    }
    return 0;
}

int ir_next(struct ir_frame *out) {
    // Oldest unreturned frame across both cameras, so callers see them in time order.
    int best_cam = -1;
    uint32_t best_index = 0;
    int64_t best_ts = 0;
    for (int c = 0; c < IR_CAMS; c++) {
        struct v4l2_buffer b;
        struct v4l2_plane pl[VIDEO_MAX_PLANES];
        for (uint32_t i = 0; i < VIDEO_MAX_FRAME && query(cams[c].fd, i, &b, pl); i++) {
            if (!b.timestamp.tv_sec || (b.flags & V4L2_BUF_FLAG_QUEUED)) continue;
            int64_t ts = b.timestamp.tv_sec * 1000000000ll + b.timestamp.tv_usec * 1000ll;
            if (ts <= cams[c].last_ts) continue;
            if (best_cam < 0 || ts < best_ts) best_cam = c, best_index = i, best_ts = ts;
        }
    }
    if (best_cam < 0) return 0;
    struct cam *c = &cams[best_cam];
    c->last_ts = best_ts;
    struct v4l2_buffer b;
    struct v4l2_plane pl[VIDEO_MAX_PLANES];
    if (!query(c->fd, best_index, &b, pl)) return 0;
    uint32_t seq = b.sequence;
    size_t size;
    const uint8_t *m = map_buffer(c, pl[0].m.fd, &size);
    if (!m || pl[0].data_offset + (size_t)c->stride * (IR_H - 1) + IR_W > size) return 0;
    const uint8_t *src = m + pl[0].data_offset;
    for (int y = 0; y < IR_H; y++) memcpy(out->px + y * IR_W, src + (size_t)c->stride * y, IR_W);
    if (!query(c->fd, best_index, &b, pl) || b.sequence != seq || (b.flags & V4L2_BUF_FLAG_QUEUED))
        return 0;  // XRService requeued the buffer while we copied
    uint64_t sum = 0;
    int n = 0;
    for (int y = 0; y < IR_H; y += 16)
        for (int x = 0; x < IR_W; x += 16, n++) sum += out->px[y * IR_W + x];
    out->cam = best_cam;
    out->seq = seq;
    out->ts_ns = best_ts;
    out->mean = (float)sum / n;
    return 1;
}
