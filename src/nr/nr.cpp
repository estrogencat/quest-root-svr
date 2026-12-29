// passthrough noise reduction: a running average of each camera's pictures. the last one is first
// moved along with the head, so the room stays lined up as you look and lean around.
// where it doesn't match the new picture, something moved, and that spot
// comes from the new picture instead of trailing. in a dim room the grain is as big as what moves,
// so matching is judged on 4x4 blocks as well as single pixels: a block's average has a quarter
// of the grain, so even dim movement shows up there.

#include "nr_api.h"
#include "depth.h"
#include "surface.h"
#include "timing.h"
#include "view.h"
#include "../pacing.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <emmintrin.h>

namespace {

constexpr int kW = 640, kH = 480;
constexpr int kGrid = 16, kGridW = kW / kGrid + 1, kGridH = kH / kGrid + 1;
constexpr int kBlock = 4;
constexpr int kBand = 60;  // rows per thread task
constexpr uint16_t kNone = 0xffff;

struct Cam {
    CameraCal cal{};
    int factor = 0;
    std::vector<float> rays;          // grid of view directions
    std::vector<uint16_t> hist;       // running average, x64
    std::vector<uint16_t> warped;     // it, turned to line up with this frame (kNone where unknown)
    std::vector<uint8_t> left, wleft; // grain left in it (255 = a single picture's), and turned the same way
    std::vector<uint8_t> raw;         // this frame, without the sensor's stuck pixels
    std::vector<float> moved;         // per block, 0..1
    double grain = 4;                 // noise level, in levels
    bool have = false;
};

struct Nr {
    void (*log)(const char*) = nullptr;
    Cam cams[4];
    double last_head[3][4]{};
    DepthFinder depth;
    Surface surface;
    bool have_depth = false;
    Clock clock;
    Timing timing;
    double last_taken = 0;
    double depth_ms = 0, draw_ms = 0;
    std::mutex shot_m;
    std::shared_ptr<const Shot> shot;  // what's drawn from
    int frames = 0;
    double moving_share = 0;
    std::thread later;  // the last picture's distances, still being worked out

    void Finish() {
        if (later.joinable()) later.join();
    }
    ~Nr() { Finish(); }

    void Log(const char* fmt, ...) {
        if (!log) return;
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof buf, fmt, ap);
        va_end(ap);
        log(buf);
    }
};

// each grid point's view direction, by running the lens backwards from its pixel
void BuildRays(Cam& cam) {
    const CameraCal& cal = cam.cal;
    cam.rays.assign((size_t)kGridW * kGridH * 3, NAN);
    for (int gy = 0; gy < kGridH; gy++)
        for (int gx = 0; gx < kGridW; gx++) {
            double tu = gx * kGrid, tv = gy * kGrid;
            double dx = (tu - cal.cx) / cal.f, dy = (tv - cal.cy) / cal.f, rd = std::hypot(dx, dy);
            double sc = rd > 1e-9 ? std::tan(std::min(rd, 1.3)) / rd : 1;
            double x = dx * sc, y = dy * sc, u, v, err = 1e9;
            for (int it = 0; it < 20; it++) {
                if (!Lens(cal, x, y, 1, &u, &v)) break;
                double eu = u - tu, ev = v - tv;
                err = std::hypot(eu, ev);
                if (err < 0.01) break;
                const double h = 1e-6;
                double ux, vx, uy, vy;
                if (!Lens(cal, x + h, y, 1, &ux, &vx) || !Lens(cal, x, y + h, 1, &uy, &vy)) break;
                double a = (ux - u) / h, b = (uy - u) / h, c = (vx - v) / h, d = (vy - v) / h;
                double det = a * d - b * c;
                if (std::fabs(det) < 1e-12) break;
                x -= (d * eu - b * ev) / det;
                y -= (-c * eu + a * ev) / det;
            }
            if (err > 0.1) continue;  // past the lens' edge
            double len = std::sqrt(x * x + y * y + 1);
            float* r = &cam.rays[((size_t)gy * kGridW + gx) * 3];
            r[0] = (float)(x / len), r[1] = (float)(y / len), r[2] = (float)(1 / len);
        }
}

// runs fn(task) for every task, spread over some threads (not all: there's a game running too)
template <class F>
void Spread(int tasks, F fn) {
    std::atomic<int> next{0};
    auto work = [&] {
        for (int t; (t = next++) < tasks;) fn(t);
    };
    std::vector<std::thread> pool;
    for (int t = 1; t < std::min(tasks, 6); t++) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
}

// stuck pixels stay put in the picture, so averaging never hides them: hold every pixel to the range
// of the ones around it
void DropSpecks(const uint8_t* in, int w, int h, std::vector<uint8_t>& out) {
    out.assign(in, in + (size_t)w * h);
    for (int y = 1; y < h - 1; y++) {
        const uint8_t *a = in + (size_t)(y - 1) * w, *b = a + w, *c = b + w;
        uint8_t* o = out.data() + (size_t)y * w;
        for (int x = 1; x < w - 1; x += 16) {
            x = std::min(x, w - 17);
            auto at = [x](const uint8_t* row, int dx) { return _mm_loadu_si128((const __m128i*)(row + x + dx)); };
            __m128i lo = at(a, -1), hi = lo;
            for (__m128i v : {at(a, 0), at(a, 1), at(b, -1), at(b, 1), at(c, -1), at(c, 0), at(c, 1)})
                lo = _mm_min_epu8(lo, v), hi = _mm_max_epu8(hi, v);
            _mm_storeu_si128((__m128i*)(o + x), _mm_min_epu8(hi, _mm_max_epu8(lo, at(b, 0))));
        }
    }
}

// makes up for the softness of being resampled twice on the way to the eyes (here and by steamvr)
void Crisp(std::vector<uint8_t>& pic, int w, int h, float amount) {
    const std::vector<uint8_t> in = pic;
    const __m128i zero = _mm_setzero_si128(), k = _mm_set1_epi16((short)(amount * 64)), half = _mm_set1_epi16(32);
    // no more than this much change, so strong edges don't get halos
    const __m128i most = _mm_set1_epi16(24), least = _mm_set1_epi16(-24);
    for (int y = 1; y < h - 1; y++)
        for (int x = 1; x < w - 1; x += 8) {
            x = std::min(x, w - 9);
            const uint8_t* p = in.data() + (size_t)y * w + x;
            auto at = [&](int off) { return _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(p + off)), zero); };
            const __m128i mid = at(0);
            __m128i edge = _mm_sub_epi16(_mm_slli_epi16(mid, 2), _mm_add_epi16(_mm_add_epi16(at(-1), at(1)), _mm_add_epi16(at(-w), at(w))));
            edge = _mm_min_epi16(_mm_max_epi16(edge, _mm_set1_epi16(-400)), _mm_set1_epi16(400));
            // leave what's likely grain alone
            edge = _mm_sub_epi16(edge, _mm_min_epi16(_mm_max_epi16(edge, _mm_set1_epi16(-7)), _mm_set1_epi16(7)));
            edge = _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(edge, k), half), 6);
            edge = _mm_min_epi16(_mm_max_epi16(edge, least), most);
            _mm_storel_epi64((__m128i*)(pic.data() + (size_t)y * w + x), _mm_packus_epi16(_mm_add_epi16(mid, edge), zero));
        }
}

float Smoothstep(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

// head is where the headset was when the pictures were taken, or null
void Process(Nr& nr, NrFrame& fr, const double (*head)[4]) {
    const float alpha = 1.0f / (1 + 7 * fr.strength / 100.0f);  // share of the new picture
    Pose was;  // the last head spot from this one
    if (head) was = Between(nr.last_head, head);

    struct Task { int c, y0; };
    std::vector<Task> tasks;
    std::vector<float> grid_u[4], grid_v[4];
    for (int c = 0; c < fr.count && c < 4; c++) {
        NrCamera& in = fr.cams[c];
        Cam& cam = nr.cams[c];
        const int f = in.factor, w = kW / f, h = kH / f;
        if (fr.strength > 0) {
            DropSpecks(in.in, w, h, cam.raw);
            in.in = cam.raw.data();
        }
        const size_t n = (size_t)w * h;
        if (memcmp(&cam.cal, &in.cal, sizeof cam.cal) != 0 || cam.rays.empty()) {
            cam.cal = in.cal;
            BuildRays(cam);
            cam.have = false;
        }
        if (cam.factor != f) cam.have = false;
        cam.factor = f;
        bool carry = fr.strength > 0 && head && cam.have;
        if (!carry) {
            cam.hist.resize(n);
            for (size_t i = 0; i < n; i++) cam.hist[i] = (uint16_t)(in.in[i] << 6);
            cam.left.assign(n, 255);
            memcpy(in.out, in.in, n);
            cam.have = fr.strength > 0;
            continue;
        }
        cam.warped.resize(n);
        cam.wleft.resize(n);
        cam.moved.assign((size_t)(w / kBlock) * (h / kBlock), 0);

        // where each grid point was in the last picture: follow it out to what it lands on (using
        // the last distances), then look back from where the camera was
        const CameraCal& cal = cam.cal;
        const Vec eye = was.Point({(float)cal.pos[0], (float)cal.pos[1], (float)cal.pos[2]});
        grid_u[c].assign((size_t)kGridW * kGridH, NAN);
        grid_v[c].assign((size_t)kGridW * kGridH, NAN);
        for (size_t k = 0; k < grid_u[c].size(); k++) {
            const float* r = &cam.rays[k * 3];
            if (std::isnan(r[0])) continue;
            double d[3], p[3], u, v;
            for (int i = 0; i < 3; i++) d[i] = cal.rot[i][0] * r[0] + cal.rot[i][1] * r[1] + cal.rot[i][2] * r[2];
            Vec at = nr.depth.scene.Hit(eye, was.Dir({(float)d[0], (float)d[1], (float)d[2]}));
            double q[3] = {at.x - cal.pos[0], at.y - cal.pos[1], at.z - cal.pos[2]};
            for (int i = 0; i < 3; i++) p[i] = cal.rot[0][i] * q[0] + cal.rot[1][i] * q[1] + cal.rot[2][i] * q[2];
            if (!Lens(cal, p[0], p[1], p[2], &u, &v)) continue;
            grid_u[c][k] = (float)(u / f), grid_v[c][k] = (float)(v / f);
        }
        for (int y = 0; y < h; y += kBand) tasks.push_back({c, y});
    }
    if (tasks.empty()) return;

    // 1: turn the running average to line up with this frame. catmull-rom, so carrying it along
    // frame after frame doesn't blur it
    Spread((int)tasks.size(), [&](int t) {
        const int c = tasks[t].c;
        Cam& cam = nr.cams[c];
        const int f = cam.factor, w = kW / f, h = kH / f;
        const std::vector<float>& gu = grid_u[c];
        const std::vector<float>& gv = grid_v[c];
        const uint16_t* hs = cam.hist.data();
        const uint8_t* ls = cam.left.data();
        float ru[kGridW], rv[kGridW];
        for (int y = tasks[t].y0; y < std::min(h, tasks[t].y0 + kBand); y++) {
            float gyf = (float)(y * f) / kGrid;
            int j0 = std::min((int)gyf, kGridH - 2);
            float ty = gyf - j0;
            for (int i = 0; i < kGridW; i++) {
                size_t a = (size_t)j0 * kGridW + i, b = a + kGridW;
                ru[i] = gu[a] + (gu[b] - gu[a]) * ty;
                rv[i] = gv[a] + (gv[b] - gv[a]) * ty;
            }
            uint16_t* out = cam.warped.data() + (size_t)y * w;
            uint8_t* lout = cam.wleft.data() + (size_t)y * w;
            for (int x = 0; x < w; x++) {
                float gxf = (float)(x * f) / kGrid;
                int i0 = std::min((int)gxf, kGridW - 2);
                float tx = gxf - i0;
                float pu = ru[i0] + (ru[i0 + 1] - ru[i0]) * tx, pv = rv[i0] + (rv[i0 + 1] - rv[i0]) * tx;
                if (!(pu >= 0 && pv >= 0 && pu < w - 1 && pv < h - 1)) {  // also catches NAN
                    out[x] = kNone;
                    lout[x] = 255;
                    continue;
                }
                int iu = (int)pu, iv = (int)pv;
                lout[x] = ls[(size_t)(int)(pv + 0.5f) * w + (int)(pu + 0.5f)];
                float fu = pu - iu, fv = pv - iv, hf;
                const uint16_t* q = hs + (size_t)iv * w + iu;
                if (iu >= 1 && iv >= 1 && iu < w - 2 && iv < h - 2) {
                    float wu[4], wv[4];
                    auto weights = [](float s, float* k) {
                        k[0] = ((-s + 2) * s - 1) * s / 2;
                        k[1] = ((3 * s - 5) * s * s + 2) / 2;
                        k[2] = ((-3 * s + 4) * s + 1) * s / 2;
                        k[3] = (s - 1) * s * s / 2;
                    };
                    weights(fu, wu);
                    weights(fv, wv);
                    const uint16_t* row = q - w - 1;
                    __m128 acc = _mm_setzero_ps();
                    for (int k = 0; k < 4; k++, row += w) {
                        __m128i px = _mm_unpacklo_epi16(_mm_loadl_epi64((const __m128i*)row), _mm_setzero_si128());
                        acc = _mm_add_ps(acc, _mm_mul_ps(_mm_cvtepi32_ps(px), _mm_set1_ps(wv[k])));
                    }
                    acc = _mm_mul_ps(acc, _mm_loadu_ps(wu));
                    acc = _mm_add_ps(acc, _mm_movehl_ps(acc, acc));
                    hf = _mm_cvtss_f32(_mm_add_ss(acc, _mm_shuffle_ps(acc, acc, 1)));
                } else {
                    float top = q[0] + (q[1] - q[0]) * fu, bot = q[w] + (q[w + 1] - q[w]) * fu;
                    hf = top + (bot - top) * fv;
                }
                out[x] = (uint16_t)std::clamp((int)(hf + 0.5f), 0, 255 << 6);
            }
        }
    });

    // 2: compare 4x4 block averages. a block's average has a quarter of the grain, so a gap
    // well past that means something there moved. spread to the blocks around it, so the
    // edges of whatever moved are covered too
    std::vector<int> moving_px(4, 0);
    for (int c = 0; c < fr.count && c < 4; c++) {
        Cam& cam = nr.cams[c];
        if (cam.warped.empty() || grid_u[c].empty()) continue;
        const int f = cam.factor, w = kW / f, h = kH / f, bw = w / kBlock, bh = h / kBlock;
        const uint8_t* in = fr.cams[c].in;
        const float bg = (float)cam.grain / kBlock;  // grain of a block average
        const float t1 = 2.5f * bg, t2 = 5.0f * bg;
        std::vector<float> raw((size_t)bw * bh, 0);
        for (int by = 0; by < bh; by++)
            for (int bx = 0; bx < bw; bx++) {
                int sc = 0, sw = 0, cnt = 0;
                for (int y = by * kBlock; y < by * kBlock + kBlock; y++)
                    for (int x = bx * kBlock; x < bx * kBlock + kBlock; x++) {
                        uint16_t hv = cam.warped[(size_t)y * w + x];
                        if (hv == kNone) continue;
                        sc += in[(size_t)y * w + x] << 6;
                        sw += hv;
                        cnt++;
                    }
                if (cnt < kBlock * kBlock / 2) { raw[(size_t)by * bw + bx] = 1; continue; }
                float gap = std::fabs((float)(sc - sw)) / (64.0f * cnt);
                raw[(size_t)by * bw + bx] = Smoothstep((gap - t1) / (t2 - t1));
            }
        for (int by = 0; by < bh; by++)
            for (int bx = 0; bx < bw; bx++) {
                float mx = 0;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        int yy = std::clamp(by + dy, 0, bh - 1), xx = std::clamp(bx + dx, 0, bw - 1);
                        mx = std::max(mx, raw[(size_t)yy * bw + xx]);
                    }
                cam.moved[(size_t)by * bw + bx] = mx;
                if (mx > 0.5f) moving_px[c]++;
            }
    }

    // 3: blend, and measure the grain for next time
    constexpr int kBins = 512;  // gap between a pixel and its neighbourhood, in 1/8 levels
    std::vector<uint32_t> spread[4];
    for (auto& s : spread) s.assign(kBins, 0);
    std::mutex spread_m;
    Spread((int)tasks.size(), [&](int t) {
        const int c = tasks[t].c;
        Cam& cam = nr.cams[c];
        const int f = cam.factor, w = kW / f, h = kH / f, bw = w / kBlock, bh = h / kBlock;
        const uint8_t* in = fr.cams[c].in;
        uint8_t* out = fr.cams[c].out;
        const float g = (float)cam.grain;
        const float t1 = 0.8f * g, t2 = 2.0f * g, close_by = 2.5f * g;
        const float settled = alpha / (2 - alpha);  // grain left once it's been still a while
        std::vector<uint32_t> bins(kBins, 0);
        uint8_t col_lo[kW + 2], col_hi[kW + 2];
        uint16_t col_sum[kW + 2];
        for (int y = tasks[t].y0; y < std::min(h, tasks[t].y0 + kBand); y++) {
            const uint8_t* r0 = in + (size_t)std::max(y - 1, 0) * w;
            const uint8_t* r1 = in + (size_t)y * w;
            const uint8_t* r2 = in + (size_t)std::min(y + 1, h - 1) * w;
            const float* mrow = cam.moved.data() + (size_t)std::min(y / kBlock, bh - 1) * bw;
            // lowest, highest and sum of each column of 3, so a 3x3 is just three of them
            for (int x = 0; x < w; x++) {
                uint8_t a = r0[x], b = r1[x], d = r2[x];
                uint8_t ab = a < b ? a : b, ba = a < b ? b : a;
                col_lo[x + 1] = ab < d ? ab : d;
                col_hi[x + 1] = ba > d ? ba : d;
                col_sum[x + 1] = (uint16_t)(a + b + d);
            }
            col_lo[0] = col_lo[1], col_hi[0] = col_hi[1], col_sum[0] = col_sum[1];
            col_lo[w + 1] = col_lo[w], col_hi[w + 1] = col_hi[w], col_sum[w + 1] = col_sum[w];
            for (int x = 0; x < w; x++) {
                const int cur = r1[x];
                const int lo = std::min(std::min(col_lo[x], col_lo[x + 1]), col_lo[x + 2]);
                const int hi = std::max(std::max(col_hi[x], col_hi[x + 1]), col_hi[x + 2]);
                const float box = (col_sum[x] + col_sum[x + 1] + col_sum[x + 2]) / 9.0f;
                bins[std::min(kBins - 1, (int)(std::fabs(cur - box) * 8))]++;

                uint16_t hv = cam.warped[(size_t)y * w + x];
                float o, left = 1;
                if (hv == kNone) {
                    o = (float)cur;
                } else {
                    float hf = hv / 64.0f;
                    // a single pixel's own gap, judged against its neighbourhood (a third of the grain)
                    float moved = Smoothstep((std::fabs(hf - box) - t1) / (t2 - t1));
                    moved = std::max(moved, mrow[std::min(x / kBlock, bw - 1)]);
                    float keep = (1 - alpha) * (1 - moved);
                    float hc = std::clamp(hf, (float)lo, (float)hi);
                    o = hc * keep + cur * (1 - keep);
                    float was = cam.wleft[(size_t)y * w + x] / 255.0f;
                    left = keep * keep * was + (1 - keep) * (1 - keep);
                }
                cam.hist[(size_t)y * w + x] = (uint16_t)std::clamp((int)(o * 64 + 0.5f), 0, 255 << 6);
                cam.left[(size_t)y * w + x] = (uint8_t)(left * 255 + 0.5f);
                // spots that haven't had time to settle (just moved) are shown lightly smoothed.
                // only what's shown: the running average stays sharp, so it clears up as it settles
                float shown = o, need = std::clamp((left - settled) / (1 - settled), 0.0f, 1.0f);
                if (need > 0.03f) {
                    const int xm = std::max(x - 1, 0), xp = std::min(x + 1, w - 1);
                    const int nb[9] = {r0[xm], r0[x], r0[xp], r1[xm], cur, r1[xp], r2[xm], r2[x], r2[xp]};
                    int sum = 0, cnt = 0;
                    for (int k : nb)
                        if (std::abs(k - cur) <= close_by) sum += k, cnt++;
                    shown += ((float)sum / cnt - shown) * need;
                }
                out[(size_t)y * w + x] = (uint8_t)std::clamp((int)(shown + 0.5f), 0, 255);
            }
        }
        std::lock_guard<std::mutex> lk(spread_m);
        for (int i = 0; i < kBins; i++) spread[c][i] += bins[i];
    });

    for (int c = 0; c < fr.count && c < 4; c++) {
        Cam& cam = nr.cams[c];
        if (grid_u[c].empty()) continue;
        // the median gap is about 0.64 of the grain's spread (mostly flat areas, so edges barely count)
        uint64_t total = 0, acc = 0;
        for (uint32_t b : spread[c]) total += b;
        int med = 0;
        while (med < kBins - 1 && (acc += spread[c][med]) < total / 2) med++;
        double g = std::clamp((med + 0.5) / 8 / 0.636, 0.5, 30.0);
        cam.grain = 0.9 * cam.grain + 0.1 * g;
    }
    int blocks = 0, moving = 0;
    for (int c = 0; c < 4; c++)
        if (!grid_u[c].empty()) blocks += (int)nr.cams[c].moved.size(), moving += moving_px[c];
    if (blocks) nr.moving_share = 0.95 * nr.moving_share + 0.05 * moving / blocks;
}

}  // namespace

extern "C" {

__declspec(dllexport) int nr_api() { return kNrApi; }

__declspec(dllexport) void* nr_create(void (*log)(const char*)) {
    Nr* nr = new Nr;
    nr->log = log;
    nr->Log("passthrough noise reduction loaded");
    return nr;
}

__declspec(dllexport) void nr_process(void* p, const NrFrame* fr) {
    Nr& nr = *(Nr*)p;
    QB_START(begin);
    nr.Finish();
    QB_TRACE("wait_depth", begin, fr->taken);
    NrFrame work = *fr;
    const double taken = nr.clock.Steady(fr->taken);
    double head[3][4];
    nr.timing.Rate(fr->head_gap);
    nr.timing.Ask([&](double delay, double h[3][4]) { return fr->head_at && fr->head_at(taken - delay, h); });
#ifdef QB_SMOOTH_TIMING
    const double gap = taken - nr.last_taken;
    const double delay = nr.timing.ForPicture(nr.have_depth ? gap : 0);
    QB_TRACE("timing", nr.timing.delay, delay);
#else
    const double delay = nr.timing.delay;
#endif
    const bool known = fr->count == 4 && fr->head_at && fr->head_at(taken - delay, head);
    QB_START(clean);
    Process(nr, work, known && nr.have_depth ? head : nullptr);
    QB_TRACE("clean", clean, begin, taken, delay, known);
    if (known) {
        auto shot = std::make_shared<Shot>();
#ifdef QB_PACING
        shot->picture = fr->taken;
#endif
        for (int c = 0; c < 4; c++) {
            const NrCamera& in = fr->cams[c];
            const size_t n = (size_t)(kW / in.factor) * (kH / in.factor);
            shot->pic[c].assign(in.out, in.out + n);
            shot->factor[c] = in.factor;
            shot->cal[c] = in.cal;
        }
        memcpy(shot->head, head, sizeof shot->head);
        const Pose was = Between(nr.last_head, head);
        memcpy(nr.last_head, head, sizeof nr.last_head);
        // after a jump (tracking lost, or a long pause) the old distances mean nothing
        const bool keep = nr.have_depth && Len(was.Point({0, 0, 0})) < 0.3f;
        const bool learn = keep && taken - nr.last_taken < 0.1;
#ifdef QB_TRANSLATION_TIMING
        if (!learn) nr.timing.ResetSlide();
#endif
        nr.last_taken = taken;
        nr.timing.Keep(fr->cams[1].in, fr->cams[2].in, shot->factor);

        // works out the distances from the pictures as they are, before they're made crisper
        auto distances = [&nr, shot, was, keep, learn, pics = std::array<std::vector<uint8_t>, 4>{shot->pic[0], shot->pic[1], shot->pic[2], shot->pic[3]},
                          factor = std::array<int, 4>{shot->factor[0], shot->factor[1], shot->factor[2], shot->factor[3]},
                          cal = std::array<CameraCal, 4>{shot->cal[0], shot->cal[1], shot->cal[2], shot->cal[3]}] {
            QB_START(depth);
            const auto start = std::chrono::steady_clock::now();
            const uint8_t* imgs[4] = {pics[0].data(), pics[1].data(), pics[2].data(), pics[3].data()};
            nr.depth.Update(imgs, factor.data(), cal.data(), keep ? &was : nullptr, [](int n, auto fn) { Spread(n, fn); });
            QB_START(surface);
            nr.surface.Update(nr.depth, learn ? &was : nullptr, shot->scene.map);
            QB_START(learn_start);
            if (learn) nr.timing.Learn(nr.depth, cal.data(), factor.data());
            QB_TRACE("depth", depth, shot->picture, surface, learn_start, keep);
            nr.depth_ms += 0.05 * (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() - nr.depth_ms);
        };
        // the room hardly changes between two pictures, so this one's shown on the last surface right
        // away, and its own distances are worked out meanwhile, for the next one
        if (keep) shot->scene = nr.surface.Moved(was);
        else distances(), shot->scene = nr.surface.scene;
        for (int c = 0; c < 4; c++)
            for (int v = 0; v < 256; v++) shot->tone[c][v] = (uint8_t)std::min(255.0, v * nr.depth.gain[c] + 0.5);
        for (int c = 0; c < 4; c++) Crisp(shot->pic[c], kW / shot->factor[c], kH / shot->factor[c], 0.25f);
        nr.have_depth = true;
        {
            std::lock_guard<std::mutex> lk(nr.shot_m);
            nr.shot = shot;
            QB_TRACE("publish", begin, shot->picture);
        }
        if (keep) nr.later = std::thread(std::move(distances));
    } else {
        nr.have_depth = false;
        std::lock_guard<std::mutex> lk(nr.shot_m);
        nr.shot.reset();
    }
    if (++nr.frames % 1500 == 0) {  // about once a minute
        nr.Finish();
        std::vector<float> inv = nr.depth.map.inv;
        std::nth_element(inv.begin(), inv.begin() + inv.size() / 2, inv.end());
        double draw;
        {
            std::lock_guard<std::mutex> lk(nr.shot_m);
            draw = nr.draw_ms;
        }
        nr.Log("passthrough: grain %.1f %.1f %.1f %.1f, moving %.0f%%, room about %.1f m away, distances %.1f ms, drawing %.1f ms, pictures %.0f ms old on arrival",
               nr.cams[0].grain, nr.cams[1].grain, nr.cams[2].grain, nr.cams[3].grain, nr.moving_share * 100,
               1 / inv[inv.size() / 2], nr.depth_ms, draw, delay * 1000);
    }
}

__declspec(dllexport) bool nr_render(void* p, const NrView* view) {
    Nr& nr = *(Nr*)p;
    std::shared_ptr<const Shot> shot;
    {
        std::lock_guard<std::mutex> lk(nr.shot_m);
        shot = nr.shot;
    }
    if (!shot) {
        QB_TRACE("empty");
        return false;
    }
    QB_START(draw);
    auto t0 = std::chrono::steady_clock::now();
    Drawer(*shot, *view).Draw([](int n, auto fn) { Spread(n, fn); });
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::lock_guard<std::mutex> lk(nr.shot_m);
    QB_TRACE("draw", draw, shot->picture);
    nr.draw_ms += 0.05 * (ms - nr.draw_ms);
    return true;
}

__declspec(dllexport) void nr_destroy(void* p) { delete (Nr*)p; }
}
