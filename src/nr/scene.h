#pragma once
// how far away things are around the head, and what a ray from near it lands on

#include <algorithm>
#include <cmath>
#include <vector>

struct Vec {
    float x, y, z;
};
inline Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec operator*(Vec a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float Len(Vec a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }

// a turn and a shift
struct Pose {
    double m[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    Vec Dir(Vec d) const {
        return {(float)(m[0][0] * d.x + m[0][1] * d.y + m[0][2] * d.z), (float)(m[1][0] * d.x + m[1][1] * d.y + m[1][2] * d.z),
                (float)(m[2][0] * d.x + m[2][1] * d.y + m[2][2] * d.z)};
    }
    Vec Point(Vec p) const { return Dir(p) + Vec{(float)m[0][3], (float)m[1][3], (float)m[2][3]}; }
};

// a^-1 * b
inline Pose Between(const double a[3][4], const double b[3][4]) {
    Pose r;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++) {
            r.m[i][j] = 0;
            for (int k = 0; k < 3; k++) r.m[i][j] += a[k][i] * (b[k][j] - (j == 3 ? a[k][3] : 0));
        }
    return r;
}

// close enough to atan2 (a thousandth of a degree or so), and much quicker
inline float Atan2(float y, float x) {
    float ax = std::fabs(x), ay = std::fabs(y);
    float a = std::min(ax, ay) / std::max(std::max(ax, ay), 1e-9f), q = a * a;
    float r = ((((((-0.0040540580f * q + 0.0218612288f) * q - 0.0559098861f) * q + 0.0964200441f) * q - 0.1390853351f) * q +
                0.1994653599f) * q - 0.3332985605f) * q * a + 0.9999993329f * a;
    if (ay > ax) r = 1.5707963f - r;
    if (x < 0) r = 3.14159265f - r;
    return y < 0 ? -r : r;
}

// 1/distance in every direction from the head, on a grid of this many degrees
template <int W, int H, int Deg>
struct Map {
    static constexpr int kW = W, kH = H;
    static constexpr float kStep = Deg * 3.14159265f / 180;
    static constexpr float kUsual = 0.5f;  // with nothing to go on, 2 m
    std::vector<float> inv = std::vector<float>((size_t)kW * kH, kUsual);

    static Vec Dir(float gx, float gy) {
        float az = (gx - (kW - 1) / 2) * kStep, el = (gy - (kH - 1) / 2) * kStep;
        return {std::sin(az) * std::cos(el), std::sin(el), -std::cos(az) * std::cos(el)};
    }
    static void Spot(Vec p, float* gx, float* gy) {
        *gx = std::clamp(Atan2(p.x, -p.z) / kStep + (kW - 1) / 2, 0.0f, kW - 1.001f);
        *gy = std::clamp(Atan2(p.y, std::sqrt(p.x * p.x + p.z * p.z)) / kStep + (kH - 1) / 2, 0.0f, kH - 1.001f);
    }
    static size_t Nearest(Vec p) {
        float gx, gy;
        Spot(p, &gx, &gy);
        return (size_t)(int)(gy + 0.5f) * kW + (int)(gx + 0.5f);
    }
    float At(Vec p) const {
        float gx, gy;
        Spot(p, &gx, &gy);
        return Blend(gx, gy);
    }
    float Blend(float gx, float gy) const {
        int x = (int)gx, y = (int)gy;
        const float* a = &inv[(size_t)y * kW + x];
        float fx = gx - x, fy = gy - y;
        float top = a[0] + (a[1] - a[0]) * fx, bot = a[kW] + (a[kW + 1] - a[kW]) * fx;
        return top + (bot - top) * fy;
    }
};

using DepthMap = Map<57, 49, 3>;

// a bigger step than this in 1/distance is a gap between two things
constexpr float kGap = 0.35f;

struct Scene {
    DepthMap map;
    DepthMap nearest, farthest;  // how near and far things get around each direction

    // readies a map for following rays into
    void Make(const DepthMap& measured, int smooth = 2) {
        const int W = DepthMap::kW, H = DepthMap::kH;
        auto each = [W, H](int x, int y, int r, auto fn) {
            for (int yy = std::max(y - r, 0); yy <= std::min(y + r, H - 1); yy++)
                for (int xx = std::max(x - r, 0); xx <= std::min(x + r, W - 1); xx++) fn((size_t)yy * W + xx, xx - x, yy - y);
        };
        map = measured;
        for (int pass = 0; pass < smooth; pass++) {
            DepthMap sharp = map;
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    float sum = 0, w = 0;
                    each(x, y, 1, [&](size_t n, int dx, int dy) {
                        float k = (float)((2 - std::abs(dx)) * (2 - std::abs(dy)));
                        sum += k * sharp.inv[n], w += k;
                    });
                    map.inv[(size_t)y * W + x] = sum / w;
                }
        }
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                float hi = 0, lo = 9;
                each(x, y, 2, [&](size_t n, int, int) { hi = std::max(hi, map.inv[n]), lo = std::min(lo, map.inv[n]); });
                nearest.inv[(size_t)y * W + x] = hi, farthest.inv[(size_t)y * W + x] = lo;
            }
    }

    bool Mixed(Vec dir) const {
        size_t n = DepthMap::Nearest(dir);
        return nearest.inv[n] - farthest.inv[n] >= kGap;
    }

    // the first thing a ray from near the head lands on
    Vec Hit(Vec from, Vec dir) const {
        const size_t n = DepthMap::Nearest(dir);
        const float hi = nearest.inv[n], lo = farthest.inv[n];
        if (hi - lo < kGap) {  // all about as far: walk onto it
            float s = 1 / map.At(dir);
            for (int i = 0; i < 5; i++) {
                Vec p = from + dir * s;
                float gap = 1 / map.At(p) - Len(p);
                s = std::max(0.1f, s + gap * 0.9f);
                if (std::fabs(gap) < 0.003f * s) break;
            }
            return from + dir * s;
        }
        // something's in front of something else: step out from the nearest until the ray lands
        const float off = Len(from);
        const float w0 = 1 / std::max(0.15f, 1 / hi - off), w1 = 1 / (1 / lo + off + 0.05f);
        const int steps = std::clamp((int)((w0 - w1) * off / 0.02f) + 2, 3, 12);
        float before = w0;
        for (int i = 1; i <= steps; i++) {
            float w = w0 + (w1 - w0) * i / steps;
            Vec p = from + dir * (1 / w);
            if (Len(p) * map.At(p) >= 1) {
                float a = before, b = w;
                for (int k = 0; k < 6; k++) {
                    float m = (a + b) / 2;
                    Vec q = from + dir * (1 / m);
                    (Len(q) * map.At(q) >= 1 ? b : a) = m;
                }
                return from + dir * (1 / b);
            }
            before = w;
        }
        return from + dir * (1 / w1);
    }
};
