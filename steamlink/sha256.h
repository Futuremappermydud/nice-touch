#ifndef NICE_TOUCH_STEAMLINK_SHA256_H
#define NICE_TOUCH_STEAMLINK_SHA256_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define NT_VRLINK_SIZE 2494688u
#define NT_VRLINK_BASE_SHA256 \
    "8ccabd2192c6988cd939be8e9adaefd7fa96b240cfe4fa7e0809fda6ec4cc92f"
#define NT_VRLINK_PATCHED_SHA256 \
    "97ee3ae3c4fe570802093c711508883b1127dc50aca8af22940272dc06c88d17"
#define NT_VRLINK_UNPATCHED_FP \
    "629934ef986f7529fb9efc08d8b7ce3a4e991b20f27c215e4b353cc72959182e"
#define NT_VRLINK_PATCHED_FP \
    "ff2e13c96bc23e63281c90e9ad96b79433e706cd7774ee919ab60e7bc76b238d"
#define NT_VRLINK_CODE_SHA256 \
    "46c66542baca2b4938a4e4611c928435a10b150d893f40f0b33358aa9b26b636"
#define NT_VRLINK_BINDINGS_COMPACT_SHA256 \
    "fe51fe621724618d72d4717a4ff924ba349d153ce629329c56fb7165254a5ed0"

typedef struct {
    uint32_t state[8];
    uint64_t total;
    uint8_t buf[64];
    size_t used;
} nt_sha256_ctx;

static inline uint32_t nt_rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static inline void nt_sha256_compress(nt_sha256_ctx *ctx, const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               (uint32_t)block[i * 4 + 3];
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = nt_rotr32(w[i - 15], 7) ^ nt_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = nt_rotr32(w[i - 2], 17) ^ nt_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = nt_rotr32(e, 6) ^ nt_rotr32(e, 11) ^ nt_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + k[i] + w[i];
        uint32_t S0 = nt_rotr32(a, 2) ^ nt_rotr32(a, 13) ^ nt_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static inline void nt_sha256_init(nt_sha256_ctx *ctx) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->total = 0;
    ctx->used = 0;
}

static inline void nt_sha256_update(nt_sha256_ctx *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    ctx->total += len;
    if (ctx->used > 0) {
        size_t take = 64u - ctx->used;
        if (len < take) take = len;
        memcpy(ctx->buf + ctx->used, p, take);
        ctx->used += take;
        p += take;
        len -= take;
        if (ctx->used == 64u) {
            nt_sha256_compress(ctx, ctx->buf);
            ctx->used = 0;
        }
    }
    while (len >= 64u) {
        nt_sha256_compress(ctx, p);
        p += 64u;
        len -= 64u;
    }
    if (len > 0) {
        memcpy(ctx->buf, p, len);
        ctx->used = len;
    }
}

static inline void nt_sha256_final(nt_sha256_ctx *ctx, uint8_t out[32]) {
    uint64_t bits = ctx->total * 8u;
    ctx->buf[ctx->used++] = 0x80u;
    if (ctx->used > 56u) {
        memset(ctx->buf + ctx->used, 0, 64u - ctx->used);
        nt_sha256_compress(ctx, ctx->buf);
        ctx->used = 0;
    }
    memset(ctx->buf + ctx->used, 0, 56u - ctx->used);
    for (int i = 0; i < 8; ++i) {
        ctx->buf[56 + i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    nt_sha256_compress(ctx, ctx->buf);
    for (int i = 0; i < 8; ++i) {
        out[i * 4]     = (uint8_t)(ctx->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(ctx->state[i]);
    }
}

static inline void nt_sha256_hex(const uint8_t digest[32], char hex[65]) {
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        hex[i * 2]     = digits[digest[i] >> 4];
        hex[i * 2 + 1] = digits[digest[i] & 0xf];
    }
    hex[64] = '\0';
}

static inline void nt_sha256_bytes_hex(const void *data, size_t len, char hex[65]) {
    nt_sha256_ctx ctx;
    uint8_t digest[32];
    nt_sha256_init(&ctx);
    nt_sha256_update(&ctx, data, len);
    nt_sha256_final(&ctx, digest);
    nt_sha256_hex(digest, hex);
}

// Accept rebuilds with the same executable layout, instructions, imports,
// relocation tables, controller path strings and data. Ignore the build ID,
// debug link, comments and unrelated read-only strings such as build dates.
static inline int nt_vrlink_fingerprint_hex(const uint8_t *data, size_t len, char hex[65]) {
    if (len != NT_VRLINK_SIZE) return 0;
    nt_sha256_ctx ctx;
    uint8_t digest[32];
    nt_sha256_init(&ctx);
    nt_sha256_update(&ctx, data, 0x29cu);
    nt_sha256_update(&ctx, data + 0x2b0u, 0x1ba500u - 0x2b0u);
    nt_sha256_update(&ctx, data + 0x1c4000u, 0x1c5400u - 0x1c4000u);
    nt_sha256_update(&ctx, data + 0x1de618u, 0x2607a0u - 0x1de618u);
    nt_sha256_update(&ctx, data + 0x260920u, NT_VRLINK_SIZE - 0x260920u);
    nt_sha256_final(&ctx, digest);
    nt_sha256_hex(digest, hex);
    return 1;
}

#endif
