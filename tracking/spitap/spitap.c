// Diagnostic LD_PRELOAD shim: logs spidev transfers and GPIO chardev ioctls
// made by vrserver (driver_cv <-> Roy). Output: $SPITAP_LOG (default /tmp/spitap.log).
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <linux/spi/spidev.h>

#define MAXFD 4096
static unsigned char kind[MAXFD]; // 1 = spidev, 2 = gpio
static int logfd = -1;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

static void openlog_(void) {
    if (logfd >= 0) return;
    const char *p = getenv("SPITAP_LOG");
    char buf[256];
    snprintf(buf, sizeof buf, "%s.%d", p ? p : "/tmp/spitap.log", getpid());
    logfd = open(buf, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
}

static void emit(const char *s, size_t n) {
    pthread_mutex_lock(&mu);
    openlog_();
    if (logfd >= 0) { ssize_t r = write(logfd, s, n); (void)r; }
    pthread_mutex_unlock(&mu);
}

static int hdr(char *o, const char *tag, int fd) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return sprintf(o, "%ld.%06ld %ld %s fd=%d", (long)ts.tv_sec, ts.tv_nsec / 1000,
                   (long)syscall(SYS_gettid), tag, fd);
}

static int hex(char *o, const unsigned char *b, unsigned n) {
    static const char h[] = "0123456789abcdef";
    char *p = o;
    for (unsigned i = 0; i < n; i++) { *p++ = h[b[i] >> 4]; *p++ = h[b[i] & 15]; }
    return (int)(p - o);
}

static void note_path(int fd, const char *path) {
    if (fd < 0 || fd >= MAXFD || !path) return;
    kind[fd] = strstr(path, "spidev") ? 1 : strstr(path, "gpio") ? 2 : 0;
    if (kind[fd]) {
        char o[512]; int n = hdr(o, "open", fd);
        n += snprintf(o + n, sizeof o - n, " %s\n", path);
        emit(o, n);
    }
}

int open(const char *path, int flags, ...) {
    static int (*real)(const char *, int, ...);
    if (!real) real = dlsym(RTLD_NEXT, "open");
    va_list ap; va_start(ap, flags); int mode = va_arg(ap, int); va_end(ap);
    int fd = real(path, flags, mode);
    note_path(fd, path);
    return fd;
}
int open64(const char *path, int flags, ...) {
    static int (*real)(const char *, int, ...);
    if (!real) real = dlsym(RTLD_NEXT, "open64");
    va_list ap; va_start(ap, flags); int mode = va_arg(ap, int); va_end(ap);
    int fd = real(path, flags, mode);
    note_path(fd, path);
    return fd;
}
int openat(int d, const char *path, int flags, ...) {
    static int (*real)(int, const char *, int, ...);
    if (!real) real = dlsym(RTLD_NEXT, "openat");
    va_list ap; va_start(ap, flags); int mode = va_arg(ap, int); va_end(ap);
    int fd = real(d, path, flags, mode);
    note_path(fd, path);
    return fd;
}
int close(int fd) {
    static int (*real)(int);
    if (!real) real = dlsym(RTLD_NEXT, "close");
    if (fd >= 0 && fd < MAXFD) kind[fd] = 0;
    return real(fd);
}

int ioctl(int fd, unsigned long req, ...) {
    static int (*real)(int, unsigned long, ...);
    if (!real) real = dlsym(RTLD_NEXT, "ioctl");
    va_list ap; va_start(ap, req); void *arg = va_arg(ap, void *); va_end(ap);
    unsigned k = (fd >= 0 && fd < MAXFD) ? kind[fd] : 0;
    if (!k) return real(fd, req, arg);

    unsigned type = (req >> 8) & 0xff, nr = req & 0xff, size = (req >> 16) & 0x3fff;
    int isxfer = (k == 1 && type == SPI_IOC_MAGIC && nr == 0 && size % sizeof(struct spi_ioc_transfer) == 0 && size);
    // Copy argument struct before the call (for gpio: request data)
    unsigned char pre[512]; unsigned psz = size < sizeof pre ? size : sizeof pre;
    if (!isxfer && arg && psz) memcpy(pre, arg, psz);

    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    int r = real(fd, req, arg);
    int e = errno;

    char *o = malloc(65536 * 2 + 1024); if (!o) { errno = e; return r; }
    int n = hdr(o, k == 1 ? "spi" : "gpio", fd);
    n += sprintf(o + n, " req=%08lx r=%d", req, r);
    if (r < 0) n += sprintf(o + n, " errno=%d", e);
    if (isxfer) {
        struct spi_ioc_transfer *x = arg;
        unsigned cnt = size / sizeof *x;
        for (unsigned i = 0; i < cnt; i++) {
            unsigned len = x[i].len > 32768 ? 32768 : x[i].len;
            n += sprintf(o + n, " | len=%u hz=%u cs=%u", x[i].len, x[i].speed_hz, x[i].cs_change);
            if (x[i].tx_buf) { n += sprintf(o + n, " tx="); n += hex(o + n, (void *)(uintptr_t)x[i].tx_buf, len); }
            if (x[i].rx_buf) { n += sprintf(o + n, " rx="); n += hex(o + n, (void *)(uintptr_t)x[i].rx_buf, len); }
        }
    } else if (arg && psz) {
        n += sprintf(o + n, " in="); n += hex(o + n, pre, psz);
        if (r >= 0 && (req >> 30) & 2) { n += sprintf(o + n, " out="); n += hex(o + n, arg, psz); }
    }
    o[n++] = '\n';
    emit(o, n);
    free(o);
    if (k == 2 && type == 0xB4 && r >= 0 && size >= 4) { // line request: new fd is the last int
        int nfd; memcpy(&nfd, (char *)arg + size - 4, 4);
        if (nfd >= 0 && nfd < MAXFD) kind[nfd] = 2;
    }
    errno = e;
    return r;
}

ssize_t read(int fd, void *buf, size_t cnt) {
    static ssize_t (*real)(int, void *, size_t);
    if (!real) real = dlsym(RTLD_NEXT, "read");
    ssize_t r = real(fd, buf, cnt);
    if (fd >= 0 && fd < MAXFD && kind[fd] && r > 0) {
        int e = errno;
        char o[4096]; int n = hdr(o, kind[fd] == 1 ? "spiread" : "gpioread", fd);
        n += sprintf(o + n, " r=%zd ", r);
        n += hex(o + n, buf, r > 1500 ? 1500 : r);
        o[n++] = '\n'; emit(o, n); errno = e;
    }
    return r;
}

ssize_t write(int fd, const void *buf, size_t cnt) {
    static ssize_t (*real)(int, const void *, size_t);
    if (!real) real = dlsym(RTLD_NEXT, "write");
    ssize_t r = real(fd, buf, cnt);
    if (fd >= 0 && fd < MAXFD && kind[fd] && fd != logfd) {
        int e = errno;
        char o[4096]; int n = hdr(o, kind[fd] == 1 ? "spiwrite" : "gpiowrite", fd);
        n += sprintf(o + n, " r=%zd ", r);
        n += hex(o + n, buf, cnt > 1500 ? 1500 : cnt);
        o[n++] = '\n'; emit(o, n); errno = e;
    }
    return r;
}
