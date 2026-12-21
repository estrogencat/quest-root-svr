#pragma once
// lossless camera picture packing, shared by the headset helper (c) and the driver (c++).
// each pixel is guessed from its neighbours (the median edge guess from jpeg-ls) and only the
// difference is stored, in an adaptive rice code. camera pictures are smooth enough that this
// roughly halves them.

#include <stddef.h>
#include <stdint.h>

#ifdef _MSC_VER
#include <intrin.h>
static __inline int sq_clz64(uint64_t v) {
    unsigned long i;
    return _BitScanReverse64(&i, v) ? 63 - (int)i : 64;
}
#else
static inline int sq_clz64(uint64_t v) { return v ? __builtin_clzll(v) : 64; }
#endif

#define SQ_ESCAPE 16  // this many ones in a row means a raw byte follows

static inline int sq_min(int a, int b) { return a < b ? a : b; }
static inline int sq_max(int a, int b) { return a < b ? b : a; }

// the median of left, up and left + up - upper left
static inline int sq_guess(const uint8_t* p, int x, int y, int w) {
    if (!y) return x ? p[-1] : 128;
    if (!x) return p[-w];
    int a = p[-1], b = p[-w];
    return sq_max(sq_min(a, b), sq_min(sq_max(a, b), a + b - p[-w - 1]));
}

static inline int sq_bitlen(uint32_t v) { return v ? 64 - sq_clz64(v) : 0; }

// the smallest k with n << k >= a, at most 7
static inline int sq_k(uint32_t a, uint32_t n) {
    int k = sq_bitlen(a) - sq_bitlen(n);
    if (k < 0) k = 0;
    if ((n << k) < a) k++;
    return k > 7 ? 7 : k;
}

// worst case output size, for sizing the buffer
static inline size_t sq_bound(int w, int h) { return (size_t)w * h * 3 + 16; }

// returns the packed size in bytes
static inline size_t sq_pack(const uint8_t* img, int w, int h, uint8_t* out) {
    uint8_t* o = out;
    uint64_t acc = 0;
    int bits = 0;
    uint32_t sum = 8, cnt = 1;
#define SQ_PUT(v, len)                                          \
    do {                                                        \
        acc = (acc << (len)) | (uint64_t)(v);                   \
        bits += (len);                                          \
        while (bits >= 8) { bits -= 8; *o++ = (uint8_t)(acc >> bits); } \
    } while (0)
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t* p = img + (size_t)y * w + x;
            int e = (int8_t)(uint8_t)(*p - sq_guess(p, x, y, w));
            uint32_t z = e >= 0 ? (uint32_t)e * 2 : (uint32_t)(-e) * 2 - 1;
            int k = sq_k(sum, cnt);
            uint32_t q = z >> k;
            if (q >= SQ_ESCAPE) {
                SQ_PUT((1u << SQ_ESCAPE) - 1, SQ_ESCAPE);
                SQ_PUT(z, 8);
            } else {
                SQ_PUT(((1u << q) - 1) << 1, q + 1);
                if (k) SQ_PUT(z & ((1u << k) - 1), k);
            }
            sum += z;
            if (++cnt == 64) { sum >>= 1; cnt >>= 1; }
        }
    if (bits) SQ_PUT(0, 8 - bits);
#undef SQ_PUT
    return (size_t)(o - out);
}

// returns 0 if the data runs out early
static inline int sq_unpack(const uint8_t* in, size_t len, uint8_t* img, int w, int h) {
    const uint8_t* end = in + len;
    uint64_t acc = 0;
    int bits = 0;
    uint32_t sum = 8, cnt = 1;
    size_t over = 0;  // zero bytes fed past the end
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            while (bits <= 56) {
                uint8_t b = 0;
                if (in < end) b = *in++; else over++;
                acc = (acc << 8) | b;
                bits += 8;
            }
            int k = sq_k(sum, cnt);
            uint64_t top = acc << (64 - bits);
            int ones = sq_clz64(~top);
            uint32_t z;
            if (ones >= SQ_ESCAPE) {
                z = (uint32_t)(top >> (64 - SQ_ESCAPE - 8)) & 255;
                bits -= SQ_ESCAPE + 8;
            } else {
                bits -= ones + 1;
                z = (uint32_t)ones << k;
                if (k) {
                    z |= (uint32_t)(acc >> (bits - k)) & ((1u << k) - 1);
                    bits -= k;
                }
            }
            uint8_t* p = img + (size_t)y * w + x;
            int e = z & 1 ? -(int)((z + 1) >> 1) : (int)(z >> 1);
            *p = (uint8_t)(sq_guess(p, x, y, w) + e);
            sum += z;
            if (++cnt == 64) { sum >>= 1; cnt >>= 1; }
        }
    // reading ahead takes at most 8 bytes past the end; more means it was cut short
    return over <= 8;
}

// pictures go in strips packed on their own, so both ends can share the work between cores
#define SQ_STRIPS 4
static inline int sq_strip_rows(int h, int i) { return h * (i + 1) / SQ_STRIPS - h * i / SQ_STRIPS; }
static inline int sq_strip_top(int h, int i) { return h * i / SQ_STRIPS; }
