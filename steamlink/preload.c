/* Rootless LD_PRELOAD helper for optional Touch Plus input over Steam Link.
 *
 * Loaded via ~/.config/systemd/user/steam.service.d/nice-touch-link.conf only
 * when the user enables the patch. Keeps LD_PRELOAD only through steam/sh/bash
 * so run_vrlink.sh -> vrlink inherits it, and strips itself from LD_PRELOAD in
 * every other process (games, steamwebhelper, FEX, pressure-vessel, vrlink).
 *
 * Inside vrlink, verifies the binary and staged user resources before patching
 * the three verified code ranges in memory and redirecting legacy_manifest.json
 * to the user's staged copy. Never modifies /opt/steamvr and needs no root.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sha256.h"
#include "steamlink_patch.h"

static char *(*real_realpath_fn)(const char *, char *) = NULL;
static int nt_link_active = 0;
static char nt_staged_manifest[PATH_MAX];

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static void strip_self_from_ld_preload(void) {
    const char *cur = getenv("LD_PRELOAD");
    if (!cur || !*cur) return;
    if (!strstr(cur, "libnice_touch_link.so")) return;

    size_t cap = strlen(cur) + 1;
    char *out = (char *)malloc(cap);
    if (!out) return;
    size_t pos = 0;

    const char *p = cur;
    while (*p) {
        while (*p == ':' || *p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ':' && *p != ' ' && *p != '\t') ++p;
        size_t len = (size_t)(p - start);
        const char suffix[] = "libnice_touch_link.so";
        size_t slen = sizeof(suffix) - 1;
        int is_self = (len >= slen &&
                       memcmp(start + len - slen, suffix, slen) == 0 &&
                       (len == slen || start[len - slen - 1] == '/'));
        if (!is_self) {
            if (pos > 0) out[pos++] = ':';
            memcpy(out + pos, start, len);
            pos += len;
        }
    }
    out[pos] = '\0';
    if (pos == 0) unsetenv("LD_PRELOAD");
    else setenv("LD_PRELOAD", out, 1);
    free(out);
}

static int read_entire_file(const char *path, uint8_t **out_buf, size_t *out_len, size_t max_len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || (size_t)st.st_size > max_len) {
        close(fd);
        return 0;
    }
    size_t size = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(size ? size : 1);
    if (!buf) {
        close(fd);
        return 0;
    }
    size_t done = 0;
    while (done < size) {
        ssize_t n = read(fd, buf + done, size - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            free(buf);
            close(fd);
            return 0;
        }
        done += (size_t)n;
    }
    close(fd);
    *out_buf = buf;
    *out_len = size;
    return 1;
}

static int file_sha256_hex(const char *path, size_t max_len, char hex[65]) {
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!read_entire_file(path, &buf, &len, max_len)) return 0;
    nt_sha256_bytes_hex(buf, len, hex);
    free(buf);
    return 1;
}

static int is_regular_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int pref_enabled(const char *home) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/.local/state/nice-touch/steam-link-patch", home) >= (int)sizeof(path))
        return 0;
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!read_entire_file(path, &buf, &len, 64)) return 0;
    int on = (len == 2 && memcmp(buf, "on", 2) == 0) ||
             (len >= 3 && memcmp(buf, "on\n", 3) == 0);
    free(buf);
    return on;
}

static int verify_staged_resources(const char *home, const char *exe_path) {
    const char suffix[] = "/tools/vrlink/bin/linuxarm64/vrlink";
    size_t exe_len = strlen(exe_path);
    size_t suf_len = sizeof(suffix) - 1;
    if (exe_len <= suf_len || strcmp(exe_path + exe_len - suf_len, suffix) != 0) return 0;
    size_t root_len = exe_len - suf_len;
    if (root_len >= PATH_MAX) return 0;

    char root[PATH_MAX];
    memcpy(root, exe_path, root_len);
    root[root_len] = '\0';

    char orig_manifest[PATH_MAX];
    char orig_touch_in_res[PATH_MAX];
    char orig_bindings[PATH_MAX];
    char staged_dir[PATH_MAX];
    char staged_bindings[PATH_MAX];
    char stamp_path[PATH_MAX];

    if (snprintf(orig_manifest, sizeof(orig_manifest), "%s/tools/vrlink/resources/legacy_manifest.json", root) >= (int)sizeof(orig_manifest) ||
        snprintf(orig_touch_in_res, sizeof(orig_touch_in_res), "%s/tools/vrlink/resources/legacy_bindings_touch.json", root) >= (int)sizeof(orig_touch_in_res) ||
        snprintf(orig_bindings, sizeof(orig_bindings), "%s/drivers/oculus/resources/input/legacy_bindings_touch.json", root) >= (int)sizeof(orig_bindings) ||
        snprintf(staged_dir, sizeof(staged_dir), "%s/.local/state/nice-touch/steamlink/resources", home) >= (int)sizeof(staged_dir) ||
        snprintf(nt_staged_manifest, sizeof(nt_staged_manifest), "%s/legacy_manifest.json", staged_dir) >= (int)sizeof(nt_staged_manifest) ||
        snprintf(staged_bindings, sizeof(staged_bindings), "%s/legacy_bindings_touch.json", staged_dir) >= (int)sizeof(staged_bindings) ||
        snprintf(stamp_path, sizeof(stamp_path), "%s/.stamp", staged_dir) >= (int)sizeof(stamp_path)) {
        return 0;
    }

    if (access(orig_touch_in_res, F_OK) == 0) return 0;
    if (!is_regular_file(nt_staged_manifest) || !is_regular_file(staged_bindings)) return 0;

    char live_manifest_hash[65];
    char live_bindings_hash[65];
    if (!file_sha256_hex(orig_manifest, 1024u * 1024u, live_manifest_hash)) return 0;
    if (!file_sha256_hex(orig_bindings, 1024u * 1024u, live_bindings_hash)) return 0;

    uint8_t *stamp_buf = NULL;
    size_t stamp_len = 0;
    if (!read_entire_file(stamp_path, &stamp_buf, &stamp_len, 256)) return 0;

    char expected_stamp[140];
    int elen = snprintf(expected_stamp, sizeof(expected_stamp), "%s %s\n", live_manifest_hash, live_bindings_hash);
    int ok = (elen > 0 && (size_t)elen == stamp_len && memcmp(stamp_buf, expected_stamp, (size_t)elen) == 0);
    free(stamp_buf);
    return ok;
}

typedef struct {
    uintptr_t base;
    int found;
} exe_lookup;

static int find_main_exe_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    exe_lookup *lookup = (exe_lookup *)data;
    if (info->dlpi_name && info->dlpi_name[0] == '\0') {
        lookup->base = info->dlpi_addr;
        lookup->found = 1;
        return 1;
    }
    return 0;
}

static int patch_live_memory(uintptr_t base, const uint8_t *orig_file) {
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) return 0;
    uintptr_t mask = ~((uintptr_t)page_size - 1u);

    // Sanity check every site against the verified unpatched file bytes first.
    for (size_t i = 0; i < NT_SL_PATCH_COUNT; ++i) {
        const uint8_t *live = (const uint8_t *)(base + nt_sl_patches[i].offset);
        if (memcmp(live, orig_file + nt_sl_patches[i].offset, nt_sl_patches[i].size) != 0)
            return 0;
    }

    for (size_t i = 0; i < NT_SL_PATCH_COUNT; ++i) {
        uintptr_t addr = base + nt_sl_patches[i].offset;
        size_t sz = nt_sl_patches[i].size;
        uintptr_t start = addr & mask;
        uintptr_t end = (addr + sz + (uintptr_t)page_size - 1u) & mask;
        if (mprotect((void *)start, (size_t)(end - start), PROT_READ | PROT_WRITE) != 0)
            return 0;
        memcpy((void *)addr, nt_sl_patches[i].bytes, sz);
        if (mprotect((void *)start, (size_t)(end - start), PROT_READ | PROT_EXEC) != 0)
            return 0;
        __builtin___clear_cache((char *)addr, (char *)(addr + sz));
    }
    return 1;
}

__attribute__((constructor))
static void nt_link_init(void) {
    real_realpath_fn = (char *(*)(const char *, char *))dlsym(RTLD_NEXT, "realpath");

    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return;
    exe[n] = '\0';

    const char *name = base_name(exe);
    if (strcmp(name, "vrlink") != 0) {
        // Preserve LD_PRELOAD through Steam and shell wrappers so run_vrlink.sh -> vrlink inherits it.
        if (strcmp(name, "steam") != 0 && strcmp(name, "bash") != 0 && strcmp(name, "sh") != 0)
            strip_self_from_ld_preload();
        return;
    }

    strip_self_from_ld_preload();

    const char *home = getenv("HOME");
    if (!home || !*home || !pref_enabled(home)) return;

    uint8_t *file_buf = NULL;
    size_t file_len = 0;
    if (!read_entire_file(exe, &file_buf, &file_len, NT_VRLINK_SIZE + 1u)) return;
    if (file_len != NT_VRLINK_SIZE) {
        free(file_buf);
        return;
    }

    char raw_hash[65];
    char fp_hash[65];
    nt_sha256_bytes_hex(file_buf, file_len, raw_hash);
    if (!nt_vrlink_fingerprint_hex(file_buf, file_len, fp_hash)) {
        free(file_buf);
        return;
    }

    int exact = (strcmp(raw_hash, NT_VRLINK_BASE_SHA256) == 0);
    if (!exact && strcmp(fp_hash, NT_VRLINK_UNPATCHED_FP) != 0) {
        fprintf(stderr, "[nice-touch] Steam Link client incompatible, patch inactive\n");
        free(file_buf);
        return;
    }

    // Verify patched result against expected fingerprint (and full SHA-256 on exact match)
    // using a separate copy while keeping orig_file intact for the live-memory check.
    uint8_t *patched = (uint8_t *)malloc(file_len);
    if (!patched) {
        free(file_buf);
        return;
    }
    memcpy(patched, file_buf, file_len);
    for (size_t i = 0; i < NT_SL_PATCH_COUNT; ++i) {
        memcpy(patched + nt_sl_patches[i].offset, nt_sl_patches[i].bytes, nt_sl_patches[i].size);
    }
    char patched_fp[65];
    char patched_hash[65];
    nt_vrlink_fingerprint_hex(patched, file_len, patched_fp);
    nt_sha256_bytes_hex(patched, file_len, patched_hash);
    free(patched);

    if (strcmp(patched_fp, NT_VRLINK_PATCHED_FP) != 0 ||
        (exact && strcmp(patched_hash, NT_VRLINK_PATCHED_SHA256) != 0)) {
        fprintf(stderr, "[nice-touch] Steam Link patched verification failed\n");
        free(file_buf);
        return;
    }

    if (!verify_staged_resources(home, exe)) {
        fprintf(stderr, "[nice-touch] Steam Link staged resources missing or stale, patch inactive\n");
        free(file_buf);
        return;
    }

    exe_lookup lookup = { 0, 0 };
    dl_iterate_phdr(find_main_exe_cb, &lookup);
    if (!lookup.found || !patch_live_memory(lookup.base, file_buf)) {
        fprintf(stderr, "[nice-touch] Steam Link in-memory patch failed\n");
        free(file_buf);
        return;
    }

    free(file_buf);
    __atomic_store_n(&nt_link_active, 1, __ATOMIC_RELEASE);
    fprintf(stderr, "[nice-touch] Steam Link Touch Plus patch active (%s)\n",
            exact ? "exact" : "compatible rebuild");
}

__attribute__((visibility("default")))
char *realpath(const char *path, char *resolved_path) {
    if (!real_realpath_fn)
        real_realpath_fn = (char *(*)(const char *, char *))dlsym(RTLD_NEXT, "realpath");
    if (__atomic_load_n(&nt_link_active, __ATOMIC_ACQUIRE) && path && !resolved_path) {
        const char suffix[] = "/resources/legacy_manifest.json";
        size_t len = strlen(path);
        size_t slen = sizeof(suffix) - 1;
        if (len >= slen && strcmp(path + len - slen, suffix) == 0)
            return strdup(nt_staged_manifest);
    }
    return real_realpath_fn ? real_realpath_fn(path, resolved_path) : NULL;
}
