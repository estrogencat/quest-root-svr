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

    void Update(const DepthMap& seen, const Pose* was_from_now) {
        // without anything narrower than about 25 degrees that's in front of something else
        DepthMap low, open;
        for (int pass = 0; pass < 2; pass++)
            for (int y = 0; y < kH; y++)
                for (int x = 0; x < kW; x++) {
                    float v = pass ? 0 : 9.0f;
                    Around(x, y, 4, [&](size_t n, int dx, int dy) {
                        if (dx * dx + dy * dy > 18) return;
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
        Soften(far_off);
        scene.Make(far_off, 0);
    }

private:
    Scene room_;  // before it's softened
    std::vector<float> still_ = std::vector<float>(kN, 0);  // how long something new has been there, frames

    // any bump in the surface bends straight walls, and flexes them as the head turns. very gentle
    // slopes keep them straight, for about half a degree of things being out of place
    static void Soften(DepthMap& m) {
        std::vector<float> sides(kN);
        for (int pass = 0; pass < 120; pass++) {
            for (int y = 0; y < kH; y++)
                for (int x = 0; x < kW; x++) {
                    const float* p = &m.inv[(size_t)y * kW + x];
                    sides[(size_t)y * kW + x] = (p[x ? -1 : 0] + 2 * p[0] + p[x < kW - 1 ? 1 : 0]) / 4;
                }
            for (int y = 0; y < kH; y++)
                for (int x = 0; x < kW; x++) {
                    const float* p = &sides[(size_t)y * kW + x];
                    m.inv[(size_t)y * kW + x] = (p[y ? -kW : 0] + 2 * p[0] + p[y < kH - 1 ? kW : 0]) / 4;
                }
        }
    }

    template <class F>
    static void Around(int x, int y, int r, F fn) {
        for (int yy = std::max(y - r, 0); yy <= std::min(y + r, kH - 1); yy++)
            for (int xx = std::max(x - r, 0); xx <= std::min(x + r, kW - 1); xx++) fn((size_t)yy * kW + xx, xx - x, yy - y);
    }
};
