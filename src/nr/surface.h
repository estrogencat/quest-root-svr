#pragma once
// the surface the pictures are drawn on: the room, as if hands and other things in front of it
// weren't there. lifting a hand off it bends the fingers or the wall behind them. left flat on it,
// both keep their shape, and the hand is only a little (about 2 degrees) out of place.

#include "depth.h"

class Surface {
public:
    static constexpr int kW = DepthMap::kW, kH = DepthMap::kH, kN = kW * kH;

    Scene scene;

    // the surface as it was, seen from where the head is now
    Scene Moved(const Pose& was_from_now) const {
        const Vec from = was_from_now.Point({0, 0, 0});
        DepthMap m;
        for (int y = 0; y < kH; y++)
            for (int x = 0; x < kW; x++)
                m.inv[(size_t)y * kW + x] = 1 / std::max(0.2f, Len(scene.Hit(from, was_from_now.Dir(DepthMap::Dir((float)x, (float)y))) - from));
        Scene s;
        s.Make(m, 0);
        return s;
    }

    void Update(const DepthFinder& depth, const Pose* was_from_now, const DepthMap& history) {
        const DepthMap& seen = depth.map;
        // remove narrow foreground objects before tracking the room
#ifdef QB_DEPTH_EDGES
        constexpr int radius = 2, radiusSquared = 4;
#else
        constexpr int radius = 4, radiusSquared = 18;
#endif
        DepthMap low, open;
        for (int pass = 0; pass < 2; pass++)
            for (int y = 0; y < kH; y++)
                for (int x = 0; x < kW; x++) {
                    float v = pass ? 0 : 9.0f;
                    Around(x, y, radius, [&](size_t n, int dx, int dy) {
                        if (dx * dx + dy * dy > radiusSquared) return;
                        v = pass ? std::max(v, low.inv[n]) : std::min(v, seen.inv[n]);
                    });
                    (pass ? open : low).inv[(size_t)y * kW + x] = v;
                }

        DepthMap far_off;
        std::vector<float> still(kN, 0);
        for (int y = 0; y < kH; y++)
            for (int x = 0; x < kW; x++) {
                const size_t n = (size_t)y * kW + x;
                const float now = seen.inv[n];
                if (!was_from_now) {
                    far_off.inv[n] = now > open.inv[n] + kGap ? open.inv[n] : now;
                    continue;
                }
                const Vec from = was_from_now->Point({0, 0, 0}), dir = was_from_now->Dir(DepthMap::Dir((float)x, (float)y));
                const float was = 1 / std::max(0.2f, Len(room_.Hit(from, dir) - from));
                if (now < was + kGap) {
                    far_off.inv[n] = was + (now - was) * std::clamp(0.1f + 1.5f * std::fabs(now - was), 0.1f, 0.7f);
                } else {
                    // something in front. if it's big and stays for good, it's part of the room after all
                    const float t = still_[DepthMap::Nearest(dir)] + (open.inv[n] > was + kGap ? 1.0f : -1.0f);
                    still[n] = std::max(t, 0.0f);
                    far_off.inv[n] = t > 150 ? now : was;
                }
            }
        still_ = still;

        room_.Make(far_off, 0);
        Stabilize(far_off, depth, was_from_now, history);
        scene.Make(far_off, 0);
    }

private:
    Scene room_;  // before it's softened
    std::vector<float> still_ = std::vector<float>(kN, 0);  // how long something new has been there, frames

#ifdef QB_PLANES
    // a plane satisfies dot(p, point) = 1, so inverse range is dot(p, ray)
    static float Dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    static Vec Cross(Vec a, Vec b) {
        return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    }

#ifdef QB_WORLD_PLANES
    struct Patch {
        Vec center, normal;
        float strength;
    };
    std::vector<Patch> patches_;

    // express the same physical plane and its footprint in the new head frame
    void MovePlanes(const Pose* was_from_now) {
        if (!was_from_now) {
            patches_.clear();
            return;
        }
        const Pose identity;
        const Pose now = Between(was_from_now->m, identity.m);
        for (auto& patch : patches_) {
            patch.center = now.Point(patch.center);
            patch.normal = now.Dir(patch.normal);
        }
    }

    static bool Project(const Patch& patch, float& x, float& y, Vec& plane) {
        const float distance = Dot(patch.center, patch.normal);
        if (distance < 0.18f || patch.center.z >= 0) return false;
        DepthMap::Spot(patch.center, &x, &y);
        plane = patch.normal * (1 / distance);
        return x > 0 && y > 0 && x < kW - 1.01f && y < kH - 1.01f;
    }

    void RetainPlanes() {
        size_t count = 0;
        for (auto patch : patches_) {
            float x, y;
            Vec plane;
            if (!Project(patch, x, y, plane)) continue;
            float total = 0, good = 0;
            Around(int(x + 0.5f), int(y + 0.5f), 7, [&](size_t n, int dx, int dy) {
                const auto& anchor = anchors_[n];
                if (anchor.confidence < 2 || anchor.age > 4) return;
                float w = 1 - float(dx * dx + dy * dy) / 49;
                if (w <= 0) return;
                float error = (Dot(plane, anchor.point) - 1) / (0.06f * Len(anchor.point));
                total += w;
                good += w / (1 + error * error);
            });
            if (total < 4) patch.strength -= 0.04f;
            else if (good < 0.5f * total) patch.strength -= 0.20f;
            else patch.strength = std::min(1.f, patch.strength + 0.12f);
            if (patch.strength > 0) patches_[count++] = patch;
        }
        patches_.resize(count);
    }

#endif

    void FitPlanes(const DepthMap& room, std::vector<float>& targets, std::vector<float>& support) {
        static const auto rays = [] {
            std::vector<Vec> d(kN);
            for (int i = 0; i < kN; ++i) d[i] = DepthMap::Dir(float(i % kW), float(i / kW));
            return d;
        }();
        constexpr int radius = 9;
        auto apply = [&](float x, float y, Vec plane, float confidence) {
            int cx = int(x + 0.5f), cy = int(y + 0.5f);
            Around(cx, cy, radius, [&](size_t n, int u, int v) {
                float dx = cx + u - x, dy = cy + v - y;
                float w = 1 - (dx * dx + dy * dy) / (radius * radius);
                if (w <= 0) return;
                float target = Dot(plane, rays[n]);
                if (target < 0.05f || target > 4.5f) return;
                float err = (target - room.inv[n]) / 0.10f;
                w = confidence * w * w / (1 + err * err);
                targets[n] += w * target;
                support[n] += w;
            });
        };
#ifdef QB_WORLD_PLANES
        RetainPlanes();
        std::vector<bool> occupied(kN);
        for (const auto& patch : patches_) {
            float x, y;
            Vec plane;
            if (!Project(patch, x, y, plane)) continue;
            Around(int(x + 0.5f), int(y + 0.5f), 4, [&](size_t n, int dx, int dy) {
                if (dx * dx + dy * dy <= 16) occupied[n] = true;
            });
        }
#endif
        for (int y = 3; y < kH; y += 5)
            for (int x = 3; x < kW; x += 5) {
#ifdef QB_WORLD_PLANES
                if (occupied[y * kW + x]) continue;
#endif
                Vec plane{};
                float confidence = 0, total = 0;
                // fit again with less influence from points off the plane
                for (int pass = 0; pass < 2; ++pass) {
                    Vec a{}, b{}, c{}, rhs{};
                    float mass = 0;
                    Around(x, y, radius, [&](size_t n, int dx, int dy) {
                        const auto& anchor = anchors_[n];
                        if (anchor.confidence < 2) return;
                        float w = 1 - float(dx * dx + dy * dy) / (radius * radius);
                        if (w <= 0) return;
                        float inv = 1 / Len(anchor.point);
                        Vec d = anchor.point * inv;
                        if (pass) {
                            float error = (inv - Dot(d, plane)) / 0.055f;
                            w /= 1 + error * error;
                        }
                        mass += w;
                        a = a + d * (w * d.x);
                        b = b + d * (w * d.y);
                        c = c + d * (w * d.z);
                        rhs = rhs + d * (w * inv);
                    });
                    Vec bc = Cross(b, c), ca = Cross(c, a), ab = Cross(a, b);
                    float det = Dot(a, bc);
                    // a thin strip of points cannot determine a plane
                    if (mass < 5 || det < 0.00005f * mass * mass * mass) break;
                    plane = (bc * rhs.x + ca * rhs.y + ab * rhs.z) * (1 / det);
                    if (!pass) total = mass;
                    else {
                        float agreement = std::clamp((mass / total - 0.55f) * 3, 0.f, 1.f);
                        confidence = std::clamp((mass - 5) / 15, 0.f, 1.f) * agreement;
                    }
                }
                if (!confidence) continue;
#ifdef QB_WORLD_PLANES
                Vec ray = rays[y * kW + x];
                float inverse = Dot(plane, ray);
                if (confidence < 0.15f || inverse < 0.08f || inverse > 2.5f || patches_.size() >= 160) continue;
                patches_.push_back({ray * (1 / inverse), plane * (1 / Len(plane)), confidence * 0.25f});
#else
                apply(float(x), float(y), plane, confidence);
#endif
            }
#ifdef QB_WORLD_PLANES
        for (const auto& patch : patches_) {
            float x, y;
            Vec plane;
            if (Project(patch, x, y, plane)) apply(x, y, plane, patch.strength);
        }
#endif
    }
#endif

    struct Anchor {
        Vec point{};
        int confidence = 0, age = 0;
    };
    std::vector<Anchor> anchors_;

    // keep each point fixed in the room, expressed in the latest camera frame
    void Stabilize(DepthMap& room, const DepthFinder& depth, const Pose* was_from_now, const DepthMap& history) {
        std::vector<Anchor> next(kN);
        if (was_from_now) {
            const Pose identity;
            Pose now = Between(was_from_now->m, identity.m);
            for (auto a : anchors_) {
                if (!a.confidence) continue;
                a.point = now.Point(a.point);
                if (a.point.z >= 0 || Len(a.point) < 0.2f) continue;
                float x, y;
                DepthMap::Spot(a.point, &x, &y);
                if (x <= 0 || y <= 0 || x >= kW - 1.01f || y >= kH - 1.01f) continue;
                auto& cell = next[(size_t)(y + 0.5f) * kW + (int)(x + 0.5f)];
                if (a.confidence > cell.confidence) cell = a;
            }
        }

        std::vector<float> rhs(kN), weight(kN);
        for (int i = 0; i < kN; i++) {
            auto& a = next[i];
            float inv = a.confidence ? 1 / Len(a.point) : 0;
            float sample = depth.measured[i];
            if (std::fabs(sample - room.inv[i]) > 0.16f) sample = 0;
            if (sample && a.confidence && std::fabs(inv - sample) < 0.09f) {
                a.confidence = std::min(a.confidence + 1, inv > 1 ? 5 : 13);
                a.age = 0;
            } else if (a.confidence) {
                ++a.age;
                if (depth.fresh[i]) --a.confidence;
                if (a.age > (inv > 1 ? 5 : 13)) a.confidence = 0;
            }
            if (!a.confidence && sample) {
                a = {DepthMap::Dir(float(i % kW), float(i / kW)) * (1 / sample), 1, 0};
            }
            if (a.confidence < 2) continue;
            // spread a sub-cell location across four nodes as it moves through the grid
            float x, y;
            DepthMap::Spot(a.point, &x, &y);
            for (int v = (int)y; v <= (int)y + 1; v++)
                for (int u = (int)x; u <= (int)x + 1; u++) {
                    float w = (1 - std::fabs(x - u)) * (1 - std::fabs(y - v));
                    int n = v * kW + u;
                    rhs[n] += w * inv;
                    weight[n] += w;
                }
        }
        anchors_.swap(next);

#ifdef QB_PLANES
        std::vector<float> target(kN), support(kN);
#ifdef QB_WORLD_PLANES
        MovePlanes(was_from_now);
#endif
        FitPlanes(room, target, support);
#endif

        // solve for inverse depth with a weak fallback where no stereo matches survive
        for (int i = 0; i < kN; i++) {
            float prior = was_from_now ? 0.03f * std::min(weight[i], 1.0f) : 0;
            rhs[i] = 0.001f * rhs[i] + 0.0015f * room.inv[i] + prior * history.inv[i];
            float denom = 1 + 0.001f * weight[i] + 0.0015f + prior;
#ifdef QB_PLANES
            const float scale = 0.003f / (1 + support[i]);
            rhs[i] += scale * target[i];
            denom += scale * support[i];
#endif
            weight[i] = 1 / denom;
        }
        std::vector<float> work(kN);
#ifdef QB_DEPTH_EDGES
        // keep the same boundaries throughout the solve, with a little blending across gaps
        std::vector<float> dx(kN), dy(kN);
        auto edge = [&](int a, int b) {
            float gap = (room.inv[a] - room.inv[b]) / 0.10f;
            return 0.025f + 0.225f / (1 + 0.5f * gap * gap);
        };
        for (int i = 0; i < kN; i++) {
            if (i % kW) dx[i] = edge(i, i - 1);
            if (i >= kW) dy[i] = edge(i, i - kW);
        }
        for (int pass = 0; pass < 12; pass++) {
            for (int i = 0; i < kN; i++) {
                const float* p = &room.inv[i];
                work[i] = p[0] + (i % kW ? dx[i] * (p[-1] - p[0]) : 0)
                               + (i % kW != kW - 1 ? dx[i + 1] * (p[1] - p[0]) : 0);
            }
            for (int i = 0; i < kN; i++) {
                const float* p = &work[i];
                float smooth = p[0] + (i >= kW ? dy[i] * (p[-kW] - p[0]) : 0)
                                    + (i < kN - kW ? dy[i + kW] * (p[kW] - p[0]) : 0);
                room.inv[i] = (smooth + rhs[i]) * weight[i];
            }
        }
#else
        for (int pass = 0; pass < 112; pass++) {
            for (int i = 0; i < kN; i++) {
                const float* p = &room.inv[i];
                work[i] = (p[i % kW ? -1 : 0] + 2 * p[0] + p[i % kW == kW - 1 ? 0 : 1]) * 0.25f;
            }
            for (int i = 0; i < kN; i++) {
                const float* p = &work[i];
                float smooth = (p[i < kW ? 0 : -kW] + 2 * p[0] + p[i >= kN - kW ? 0 : kW]) * 0.25f;
                room.inv[i] = (smooth + rhs[i]) * weight[i];
            }
        }
#endif
        if (!was_from_now) return;
        // ignore small depth fluctuations while still, releasing smoothly with motion
        const auto& m = was_from_now->m;
        float turn = (float)std::sqrt(std::max(0.0, 3 - m[0][0] - m[1][1] - m[2][2]));
        float motion = Len(was_from_now->Point({0, 0, 0})) / 0.005f + turn / 0.006f;
        float quiet = std::max(0.0f, 1 - motion);
        for (int i = 0; i < kN; i++) {
            float delta = room.inv[i] - history.inv[i];
            room.inv[i] -= quiet * std::clamp(delta, -0.012f, 0.012f);
#ifdef QB_PLANES
            // history already accounts for the head movement
            float limit = 0.004f * support[i] / (1 + support[i]);
            room.inv[i] -= (1 - quiet) * std::clamp(delta, -limit, limit);
#endif
        }
    }

    template <class F>
    static void Around(int x, int y, int r, F fn) {
        for (int yy = std::max(y - r, 0); yy <= std::min(y + r, kH - 1); yy++)
            for (int xx = std::max(x - r, 0); xx <= std::min(x + r, kW - 1); xx++) fn((size_t)yy * kW + xx, xx - x, yy - y);
    }
};
