#pragma once
// how far away everything is, all around the head, measured from the cameras that see the same
// thing from different spots. for each direction on a 3 degree grid, every distance is tried: at
// the right one, the cameras agree on what's there. blank walls say nothing, so neighbouring
// directions are pulled together, and the last frame's answer (moved along with the head) helps.

#include "../fisheye.h"
#include "scene.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include <emmintrin.h>

inline float Dot(const float* a, const float* b, int n) {
    __m128 sum = _mm_setzero_ps();
    int k = 0;
    for (; k + 4 <= n; k += 4) sum = _mm_add_ps(sum, _mm_mul_ps(_mm_loadu_ps(a + k), _mm_loadu_ps(b + k)));
    float part[4], all;
    _mm_storeu_ps(part, sum);
    all = part[0] + part[1] + part[2] + part[3];
    for (; k < n; k++) all += a[k] * b[k];
    return all;
}

class DepthFinder {
public:
    static constexpr int kW = DepthMap::kW, kH = DepthMap::kH, kN = kW * kH;
    static constexpr int kLevels = 60;
    static constexpr float kInv0 = 0.05f, kInvStep = 0.075f;  // 20 m to 22 cm
    static constexpr int kPatch = 7;
    static constexpr int kPx = kPatch * kPatch;
    static constexpr int kHalfW = 320, kHalfH = 240;

    DepthMap map;
    // only freshly scored stereo matches can confirm an anchor
    std::vector<float> measured = std::vector<float>(kN);
    std::vector<uint8_t> fresh = std::vector<uint8_t>(kN);
    Scene scene;                    // it, made ready for following rays into
    std::array<std::vector<uint8_t>, 4> half, half_before;  // half-size pictures, and the last ones
    double gain[4] = {1, 1, 1, 1};  // evens out the cameras' brightness

    // imgs are the cleaned pictures. was_from_now turns this frame's head spot into the last one's
    template <class Runner>
    void Update(const uint8_t* const imgs[4], const int factor[4], const CameraCal cal[4], const Pose* was_from_now, Runner run) {
        if (table_.empty() || memcmp(cal, cal_, sizeof cal_) != 0 || memcmp(factor, factor_, sizeof factor_) != 0) BuildTable(cal, factor);

        half.swap(half_before);
        for (int c = 0; c < 4; c++) Halve(imgs[c], factor[c], half[c]);
        DepthMap before;
        if (was_from_now) {
            const Vec o = was_from_now->Point({0, 0, 0});
            for (int y = 0; y < kH; y++)
                for (int x = 0; x < kW; x++) {
                    Vec p = scene.Hit(o, was_from_now->Dir(DepthMap::Dir((float)x, (float)y)));
                    before.inv[(size_t)y * kW + x] = 1 / std::max(0.2f, Len(p - o));  // from where the head is now
                }
        }

        // a quarter of the directions get measured each frame, in turns, plus any where the picture
        // changed. the rest keep what they had
        turn_++;
        cost_.resize((size_t)kN * kLevels);
        means_.resize((size_t)kN * 4, -1);
        constexpr int kTasks = 24;
        run(kTasks, [&](int t) {
            for (int n = t; n < kN; n += kTasks) {
                fresh[n] = !was_from_now || n % kW % 2 + n / kW % 2 * 2 == turn_ % 4 || Changed(n, before);
                if (fresh[n]) Score(n, was_from_now ? &before : nullptr);
            }
        });
        Smooth(run);

        // best level for each direction, finer than the steps
        std::vector<float> found(kN);
        for (int n = 0; n < kN; n++) {
            const float* s = &sum_[(size_t)n * kLevels];
            int b = (int)(std::min_element(s, s + kLevels) - s);
            float off = 0;
            if (b > 0 && b < kLevels - 1) {
                float d = s[b - 1] - 2 * s[b] + s[b + 1];
                if (d > 1e-6f) off = std::clamp((s[b - 1] - s[b + 1]) / (2 * d), -0.5f, 0.5f);
            }
            found[n] = kInv0 + (b + off) * kInvStep;
            measured[n] = fresh[n] && !blind_[n] && cost_[(size_t)n * kLevels + b] < 0.42f ? found[n] : 0;
        }
        // drop lone spots: the middle value of each 3x3
        std::vector<float> calm = found;
        for (int y = 1; y < kH - 1; y++)
            for (int x = 1; x < kW - 1; x++) {
                float nb[9];
                for (int k = 0; k < 9; k++) nb[k] = found[(size_t)(y + k / 3 - 1) * kW + x + k % 3 - 1];
                std::nth_element(nb, nb + 4, nb + 9);
                calm[(size_t)y * kW + x] = nb[4];
            }
        // a bend in the distances bends the picture, so keep them gentle in both space and time
        for (int y = 0; y < kH; y++)
            for (int x = 0; x < kW; x++) {
                float sum = 0, w = 0;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        int yy = y + dy, xx = x + dx;
                        if (yy < 0 || xx < 0 || yy >= kH || xx >= kW) continue;
                        float v = calm[(size_t)yy * kW + xx];
                        if (std::fabs(v - calm[(size_t)y * kW + x]) > kGap) continue;  // another thing
                        float k = (float)((2 - std::abs(dx)) * (2 - std::abs(dy)));
                        sum += k * v, w += k;
                    }
                float now = sum / w;
                size_t n = (size_t)y * kW + x;
                if (was_from_now) {
                    float gap = now - before.inv[n];
                    now = before.inv[n] + gap * std::clamp(0.2f + 1.5f * std::fabs(gap), 0.2f, 0.8f);
                }
                map.inv[n] = now;
            }
        scene.Make(map, 0);
        UpdateGains();
    }

    // where a spot is in a camera's half-size picture
    static bool See(const CameraCal& c, int factor, Vec p, float* u, float* v) {
        double d[3] = {p.x - c.pos[0], p.y - c.pos[1], p.z - c.pos[2]}, q[3];
        for (int i = 0; i < 3; i++) q[i] = c.rot[0][i] * d[0] + c.rot[1][i] * d[1] + c.rot[2][i] * d[2];
        double uu, vv;
        if (!Lens(c, q[0], q[1], q[2], &uu, &vv)) return false;
        // averaging 2x2 shifts the picture half a pixel; smaller ones come with pixels skipped instead
        double off = factor == 1 ? 0.5 : 0;
        *u = (float)((uu - off) / 2), *v = (float)((vv - off) / 2);
        return true;
    }

private:
    // where a direction at some distance lands in a camera's half-size picture, and how that moves
    // with small turns sideways (a) and up (b)
    struct Spot {
        float u, v, ua, va, ub, vb;  // u < 0: not seen
    };
    CameraCal cal_[4]{};
    int factor_[4]{};
    std::vector<Spot> table_;  // node, level, camera
    std::vector<float> cost_, sum_, means_, path_[8], doubt_;
    std::vector<uint8_t> blind_ = std::vector<uint8_t>(kN, 0);
    int turn_ = 0;

public:
    static void Halve(const uint8_t* in, int factor, std::vector<uint8_t>& out) {
        out.resize((size_t)kHalfW * kHalfH);
        const int w = 640 / factor;
        for (int y = 0; y < kHalfH; y++)
            for (int x = 0; x < kHalfW; x++) {
                uint8_t& o = out[(size_t)y * kHalfW + x];
                if (factor == 1) {
                    const uint8_t* p = in + (size_t)y * 2 * w + x * 2;
                    o = (uint8_t)((p[0] + p[1] + p[w] + p[w + 1] + 2) >> 2);
                } else {
                    o = in[(size_t)(y * 2 / factor) * w + x * 2 / factor];
                }
            }
    }

private:
    void BuildTable(const CameraCal cal[4], const int factor[4]) {
        memcpy(factor_, factor, sizeof factor_);
        memcpy(cal_, cal, sizeof cal_);
        table_.assign((size_t)kN * kLevels * 4, Spot{-1, 0, 0, 0, 0, 0});
        const float spread = 0.6f * 3.14159265f / 180;  // between patch samples
        for (int n = 0; n < kN; n++) {
            Vec d = DepthMap::Dir((float)(n % kW), (float)(n / kW));
            float flat = std::sqrt(d.x * d.x + d.z * d.z);
            Vec a{-d.z / flat, 0, d.x / flat};                        // sideways
            Vec b{-d.x * d.y / flat, flat, -d.z * d.y / flat};        // up
            for (int l = 0; l < kLevels; l++) {
                float r = 1 / (kInv0 + l * kInvStep);
                for (int c = 0; c < 4; c++) {
                    float u, v, u1, v1, u2, v2;
                    if (!See(cal[c], factor[c], d * r, &u, &v) || !See(cal[c], factor[c], (d + a * spread) * r, &u1, &v1) ||
                        !See(cal[c], factor[c], (d + b * spread) * r, &u2, &v2))
                        continue;
                    Spot s{u, v, u1 - u, v1 - v, u2 - u, v2 - v};
                    float ru = (std::fabs(s.ua) + std::fabs(s.ub)) * (kPatch / 2), rv = (std::fabs(s.va) + std::fabs(s.vb)) * (kPatch / 2);
                    if (u - ru < 1 || v - rv < 1 || u + ru > kHalfW - 3 || v + rv > kHalfH - 3) continue;
                    table_[((size_t)n * kLevels + l) * 4 + c] = s;
                }
            }
        }
    }

    // one direction: how badly the cameras disagree at each distance
    void Score(int n, const DepthMap* before) {
        float was = before ? before->inv[n] : 0;
        for (int c = 0; c < 4; c++) means_[(size_t)n * 4 + c] = -1;
        bool blinded = false;
        for (int l = 0; l < kLevels; l++) {
            const Spot* spots = &table_[((size_t)n * kLevels + l) * 4];
            float px[4][kPx], var[4], mean[4];
            int seen[4], count = 0;
            bool glare = false;
            for (int c = 0; c < 4; c++) {
                const Spot& s = spots[c];
                if (s.u < 0) continue;
                const uint8_t* img = half[c].data();
                float sum = 0, top_px = 0;
                int k = 0;
                for (int j = -kPatch / 2; j <= kPatch / 2; j++)
                    for (int i = -kPatch / 2; i <= kPatch / 2; i++, k++) {
                        float u = s.u + s.ua * i + s.ub * j, v = s.v + s.va * i + s.vb * j;
                        int iu = (int)u, iv = (int)v;
                        float fu = u - iu, fv = v - iv;
                        const uint8_t* p = img + (size_t)iv * kHalfW + iu;
                        float top = p[0] + (p[1] - p[0]) * fu, bot = p[kHalfW] + (p[kHalfW + 1] - p[kHalfW]) * fu;
                        px[c][k] = top + (bot - top) * fv;
                        sum += px[c][k];
                        top_px = std::max(top_px, px[c][k]);
                    }
                mean[c] = sum / kPx;
                float sq;
                for (k = 0; k < kPx; k++) px[c][k] -= mean[c];
                sq = Dot(px[c], px[c], kPx);
                var[c] = sq / kPx;
                // glare around a light looks different to each camera, so it's no use here
                if (top_px > 170) var[c] = 0, glare = true;
                seen[count++] = c;
            }
            float agree = 0;
            int pairs = 0;
            for (int i = 0; i < count; i++)
                for (int j = i + 1; j < count; j++, pairs++) {
                    const float *a = px[seen[i]], *b = px[seen[j]];
                    const float dot = Dot(a, b, kPx);
                    if (var[seen[i]] == 0 || var[seen[j]] == 0) continue;
                    // leftover grain makes blank spots agree by luck; the constant keeps them quiet
                    agree += dot / kPx / std::sqrt((var[seen[i]] + 3) * (var[seen[j]] + 3));
                }
            float cost = pairs ? 1 - agree / pairs : 1;
            float inv = kInv0 + l * kInvStep;
            cost += 0.02f * std::fabs(inv - DepthMap::kUsual);
            blinded |= glare && inv < 1.2f;
            if (before) cost += std::min(0.12f, 0.3f * std::fabs(inv - was));
            cost_[(size_t)n * kLevels + l] = cost;
            // remember the brightness each camera saw, at about the right distance
            float at = before ? was : DepthMap::kUsual;
            if (std::fabs(inv - at) <= kInvStep / 2)
                for (int i = 0; i < count; i++) means_[(size_t)n * 4 + seen[i]] = mean[seen[i]];
        }
        // looking at a bright light: nothing that seems closer can be trusted either
        blind_[n] = blinded;
        if (blinded)
            for (int l = 0; l < kLevels; l++)
                cost_[(size_t)n * kLevels + l] = 0.8f + 0.4f * std::fabs(kInv0 + l * kInvStep - DepthMap::kUsual);
    }

    static float Sample(const std::vector<uint8_t>& img, float u, float v) {
        int iu = (int)u, iv = (int)v;
        float fu = u - iu, fv = v - iv;
        const uint8_t* p = img.data() + (size_t)iv * kHalfW + iu;
        float top = p[0] + (p[1] - p[0]) * fu, bot = p[kHalfW] + (p[kHalfW + 1] - p[kHalfW]) * fu;
        return top + (bot - top) * fv;
    }

    // does a direction look different from when it was last measured?
    bool Changed(int n, const DepthMap& before) const {
        int l = std::clamp((int)((before.inv[n] - kInv0) / kInvStep + 0.5f), 0, kLevels - 1);
        for (int c = 0; c < 4; c++) {
            const Spot& s = table_[((size_t)n * kLevels + l) * 4 + c];
            float old = means_[(size_t)n * 4 + c];
            if (s.u < 0 || old < 0) continue;
            float sum = 0;
            for (int j = -1; j <= 1; j++)
                for (int i = -1; i <= 1; i++) sum += Sample(half[c], s.u + 2 * (s.ua * i + s.ub * j), s.v + 2 * (s.va * i + s.vb * j));
            if (std::fabs(sum / 9 - old) > 3 + 0.06f * old) return true;
        }
        return false;
    }

    // semi-global matching: each direction's best distance, given its neighbours'
    template <class Runner>
    void Smooth(Runner run) {
        constexpr float kSlope = 0.06f, kJump = 0.45f;
        sum_.assign((size_t)kN * kLevels, 0);
        // a light's glare streaks move with each camera's lens, so around one it's easy to see near
        // things that aren't there
        doubt_ = cost_;
        for (int n = 0; n < kN; n++) {
            bool lit = false;
            for (int y = std::max(n / kW - 5, 0); y <= std::min(n / kW + 5, kH - 1) && !lit; y++)
                for (int x = std::max(n % kW - 5, 0); x <= std::min(n % kW + 5, kW - 1) && !lit; x++) lit = blind_[(size_t)y * kW + x];
            if (lit)
                for (int l = 0; l < kLevels; l++) doubt_[(size_t)n * kLevels + l] += 0.35f * std::clamp((kInv0 + l * kInvStep - 0.7f) / 0.4f, 0.0f, 1.0f);
        }
        const int steps[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, -1}, {1, -1}, {-1, 1}};
        for (auto& p : path_) p.resize((size_t)kN * kLevels);
        run(4, [&](int task) {
          for (int t = task; t < 8; t += 4) {
            const int* st = steps[t];
            std::vector<float>& path = path_[t];
            for (int q = 0; q < kN; q++) {
                int n = st[1] > 0 || (st[1] == 0 && st[0] > 0) ? q : kN - 1 - q;
                int x = n % kW - st[0], y = n / kW - st[1];
                float* out = &path[(size_t)n * kLevels];
                const float* c = &doubt_[(size_t)n * kLevels];
                if (x < 0 || y < 0 || x >= kW || y >= kH) {
                    memcpy(out, c, sizeof(float) * kLevels);
                } else {
                    const float* p = &path[((size_t)y * kW + x) * kLevels];
                    float lo = *std::min_element(p, p + kLevels);
                    // a copy with big ends, so every level has a neighbour on both sides
                    float pad[kLevels + 2];
                    pad[0] = pad[kLevels + 1] = 1e9f;
                    memcpy(pad + 1, p, sizeof(float) * kLevels);
                    const __m128 base = _mm_set1_ps(lo), jump = _mm_set1_ps(lo + kJump), slope = _mm_set1_ps(kSlope);
                    for (int l = 0; l < kLevels; l += 4) {
                        __m128 side = _mm_add_ps(_mm_min_ps(_mm_loadu_ps(pad + l), _mm_loadu_ps(pad + l + 2)), slope);
                        __m128 b = _mm_min_ps(_mm_min_ps(_mm_loadu_ps(pad + l + 1), jump), side);
                        _mm_storeu_ps(out + l, _mm_sub_ps(_mm_add_ps(_mm_loadu_ps(c + l), b), base));
                    }
                }
            }
          }
        });
        for (auto& p : path_)
            for (size_t i = 0; i < sum_.size(); i++) sum_[i] += p[i];
    }

    void UpdateGains() {
        const int chain[3][2] = {{1, 2}, {1, 0}, {2, 3}};  // match the second to the first
        double target[4] = {1, 1, 1, 1};
        for (auto& ch : chain) {
            double a = 0, b = 0;
            int cnt = 0;
            for (int n = 0; n < kN; n++) {
                float ma = means_[(size_t)n * 4 + ch[0]], mb = means_[(size_t)n * 4 + ch[1]];
                if (ma < 0 || mb < 0 || ma > 230 || mb > 230) continue;
                a += ma, b += mb, cnt++;
            }
            target[ch[1]] = cnt > 20 && b > 100 ? std::clamp(target[ch[0]] * a / b, 0.5, 2.0) : target[ch[0]];
        }
        for (int c = 0; c < 4; c++) gain[c] += 0.1 * (target[c] - gain[c]);
    }
};
