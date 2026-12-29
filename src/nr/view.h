#pragma once
// draws what each eye would see from where the head is now, out of pictures taken a moment ago:
// follow each eye ray to what it lands on, then find that spot in the cameras. only done every 16
// pixels, and filled in between.

#include "depth.h"
#include "nr_api.h"

// everything needed to draw from one round of pictures
struct Shot {
#ifdef QB_PACING
    double picture;
#endif
    std::vector<uint8_t> pic[4];
    int factor[4];
    CameraCal cal[4];
    Scene scene;
    uint8_t tone[4][256];
    double head[3][4];
};

constexpr int kCell = 16;

// where a spot of an eye's picture is in each camera, and how much of it comes from there
struct Node {
    float u[4], v[4], w[4];
    bool ok[4];
};

class Drawer {
public:
    Drawer(const Shot& shot, const NrView& view) : shot_(shot), view_(view), then_(Between(shot.head, view.head)) {
        for (int e = 0; e < 2; e++) eye_[e] = then_.Point({(e ? 0.5f : -0.5f) * (float)view.ipd, 0, 0});
    }

    template <class Runner>
    void Draw(Runner run) {
        const int nx = view_.eye_w / kCell, ny = view_.eye_h / kCell, row_n = nx + 1;
        nodes_.resize((size_t)row_n * (ny + 1) * 2);
        run(8, [&](int t) {
            for (int q = t; q < (ny + 1) * 2; q += 8)
                for (int i = 0; i <= nx; i++) {
                    const int e = q / (ny + 1);
                    Find(e, shot_.scene.Hit(eye_[e], Ray(i * kCell, q % (ny + 1) * kCell)), &nodes_[(size_t)q * row_n + i]);
                }
        });
        run(ny, [&](int j) {
            std::vector<int> sums((size_t)view_.eye_w * kCell);
            for (int e = 0; e < 2; e++) {
                std::fill(sums.begin(), sums.end(), 0);
                const size_t first = ((size_t)e * (ny + 1) + j) * row_n;
                for (int i = 0; i < nx; i++) Fill(&nodes_[first + i], row_n, &sums[(size_t)i * kCell], view_.eye_w);
                for (int y = 0; y < kCell; y++) Put(e, j * kCell + y, &sums[(size_t)y * view_.eye_w]);
            }
        });
    }

private:
    const Shot& shot_;
    const NrView& view_;
    Pose then_;  // head then, from head now
    Vec eye_[2];
    std::vector<Node> nodes_;

    Vec Ray(int x, int y) const {
        const float dx = (float)(x - view_.eye_w / 2), dy = (float)(y - view_.eye_h / 2), r = std::hypot(dx, dy);
        const float a = r / (float)view_.focal, s = r > 0 ? std::sin(a) / r : 0;
        return then_.Dir({dx * s, -dy * s, -std::cos(a)});
    }

    void Find(int e, Vec p, Node* n) const {
        auto smooth = [](double s) { s = std::clamp(s, 0.0, 1.0); return s * s * (3 - 2 * s); };
        // nearest view first, as each eye mostly gets one camera's picture. the others fill in
        const int order[4] = {e ? 2 : 1, e ? 3 : 0, e ? 1 : 2, e ? 0 : 3};
        float covered = 0;
        bool enough = false;
        for (int c : order) {
            n->ok[c] = false;
            n->u[c] = n->v[c] = n->w[c] = 0;
            if (enough) continue;
            const CameraCal& cal = shot_.cal[c];
            double r[3] = {p.x - cal.pos[0], p.y - cal.pos[1], p.z - cal.pos[2]}, z[3], u, v, th;
            for (int k = 0; k < 3; k++) z[k] = cal.rot[0][k] * r[0] + cal.rot[1][k] * r[1] + cal.rot[2][k] * r[2];
            n->ok[c] = Lens(cal, z[0], z[1], z[2], &u, &v, &th);
            if (!n->ok[c]) continue;
            n->u[c] = (float)(u / shot_.factor[c]), n->v[c] = (float)(v / shot_.factor[c]);
            // down to nothing 4 degrees (a whole step) before the lens' edge, or the last steps would
            // come out as dark squares
            const double edge = std::min(std::min(u, 639 - u), std::min(v, 479 - v)), angle = kLensMaxAngle - 0.07 - th;
            n->w[c] = (float)(smooth(edge / 40) * smooth(angle / 0.14)) * (1 - covered);
            covered += n->w[c];
            // well inside this one's view, so the spots around here won't need the others either
            enough = edge > 70 && angle > 0.24 && covered > 0.999f;
        }
    }

    // one square of the picture, in between its corners
    void Fill(const Node* at, int row, int* out, int stride) const {
        const Node &a = at[0], &b = at[1], &c = at[row], &d = at[row + 1];
        for (int k = 0; k < 4; k++) {
            if (!(a.ok[k] && b.ok[k] && c.ok[k] && d.ok[k])) continue;
            if (a.w[k] + b.w[k] + c.w[k] + d.w[k] < 0.004f) continue;
            const int f = shot_.factor[k], pw = 640 / f, ph = 480 / f;
            const uint8_t* pic = shot_.pic[k].data();
            const uint8_t* tone = shot_.tone[k];
            for (int y = 0; y < kCell; y++) {
                const float fy = (float)y / kCell;
                auto mix = [&](const float* p, const float* q) { return p[k] + (q[k] - p[k]) * fy; };
                const float u0 = mix(a.u, c.u), v0 = mix(a.v, c.v), w0 = mix(a.w, c.w);
                const float u1 = mix(b.u, d.u), v1 = mix(b.v, d.v), w1 = mix(b.w, d.w);
                // in 1/65536ths
                int u = (int)(u0 * 65536), v = (int)(v0 * 65536), w = (int)(w0 * 65536);
                const int du = (int)((u1 - u0) * 65536 / kCell), dv = (int)((v1 - v0) * 65536 / kCell), dw = (int)((w1 - w0) * 65536 / kCell);
                int* s = out + (size_t)y * stride;
                for (int x = 0; x < kCell; x++, u += du, v += dv, w += dw) {
                    const int cu = std::clamp(u, 0, ((pw - 1) << 16) - 1), cv = std::clamp(v, 0, ((ph - 1) << 16) - 1);
                    const int fu = (cu >> 8) & 255, fv = (cv >> 8) & 255;
                    const uint8_t* p = pic + (size_t)(cv >> 16) * pw + (cu >> 16);
                    const int top = p[0] * (256 - fu) + p[1] * fu, bot = p[pw] * (256 - fu) + p[pw + 1] * fu;
                    s[x] += tone[(top * (256 - fv) + bot * fv + 32768) >> 16] * (w >> 8);
                }
            }
        }
    }

    void Put(int e, int y, const int* sums) const {
        uint8_t* o = view_.out + ((size_t)y * 2 + e) * view_.eye_w * (view_.yuyv ? 2 : 4);
        for (int x = 0; x < view_.eye_w; x++) {
            uint32_t g = (uint32_t)std::clamp((sums[x] + 128) >> 8, 0, 255);
            if (view_.yuyv)
                ((uint16_t*)o)[x] = (uint16_t)(g | 0x8000);  // brightness, with no color
            else
                ((uint32_t*)o)[x] = g * 0x010101u | 0xff000000u;
        }
    }
};
