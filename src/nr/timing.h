#pragma once
// when the pictures were really taken. each one is stamped as it shows up on the headset, which is
// some unknown time after the fact, and steamvr's head positions have a delay of their own. but
// when the head speeds up or slows down, only the right delay makes one picture line up with the
// one before it. so keep score for a range of delays, and use the best.

#include "depth.h"

struct Clock {
    static constexpr double kFrame = 0.040;  // the cameras' own steady beat, seconds
    double last = 0, frame = kFrame;
    // evens out a stamp: they wobble by a few ms, the cameras don't
    double Steady(double stamp) {
        double n = std::round((stamp - last) / frame), want = last + n * frame, off = stamp - want;
        if (last == 0 || n < 1 || n > 25 || std::fabs(off) > 0.012) {
            last = stamp;
            return last;
        }
        last = want + 0.08 * off;
        frame = std::clamp(frame + 0.004 * off / n, kFrame * 0.998, kFrame * 1.002);
        return last;
    }
};

class Timing {
public:
    static constexpr int kTries = 26;
    static constexpr double kTry = 0.004, kFirst = -0.020;  // -20 to 80 ms. steamvr's positions can run late, more so when the wifi's busy
    double delay = 0.036;                  // typical for a quest 2 through virtual desktop

    // the delay is about 22 ms shorter while a game runs at half rate. that's known from how often
    // head positions come in, so switch right away instead of learning it all over again
    void Rate(double gap) {
        if (gap <= 0) return;
        if (gap_ == 0) gap_ = gap;
        const bool half = gap > gap_;
        changed_ = std::max(gap, gap_) > 1.5 * std::min(gap, gap_) ? changed_ + 1 : 0;
        if (changed_ < 10) return;  // a short hiccup looks the same at first
        changed_ = 0;
        gap_ = gap;
        usual_[!half] = delay;
        delay = std::isnan(usual_[half]) ? std::clamp(delay + (half ? -0.022 : 0.022), kFirst + kTry, kFirst + (kTries - 2) * kTry) : usual_[half];
        std::fill_n(score_, kTries, 0.0);
        std::fill_n(quick_, kTries, 0.0);
        quick_count_ = 0;
        seen_ = 25;  // so it gets to fine-tune the guess sooner
    }

#ifdef QB_SMOOTH_TIMING
    // ease corrections unless the same moment in the tracking history shifted with them
    double ForPicture(double gap) {
        const double change = delay - applied_;
        if (gap <= 0 || gap >= 0.1 || std::fabs(change) <= kTry) return applied_ = delay;
        if (now_.ok && before_.ok && std::fabs(gap - Clock::kFrame) < 0.0015) {
            auto sample = [&](double when, int i, int j) {
                const double x = std::clamp((when - kFirst) / kTry, 0.0, double(kTries - 1));
                const int t = std::min((int)x, kTries - 2);
                return now_.head[t][i][j] * (1 - (x - t)) + now_.head[t + 1][i][j] * (x - t);
            };
            double motion = 0, residual = 0;
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 4; j++) {
                    const double shift = sample(applied_, i, j) - sample(delay, i, j);
                    motion += shift * shift;
                    for (int t : {3, 5, 7}) {  // -8, 0 and 8 ms
                        const double revised = sample(kFirst + t * kTry + gap, i, j);
                        const double error = revised - before_.head[t][i][j] - shift;
                        residual += error * error;
                    }
                }
            if (motion < 0.0002 * 0.0002 || residual < 3 * 0.25 * 0.25 * motion) return applied_ = delay;
        }
        applied_ += std::clamp(change, -kTry, kTry);
        return applied_;
    }
#endif

    // the untouched lower pictures. the cleaned ones won't do: they're lined up by this very delay,
    // so they'd agree with whatever it was
    void Keep(const uint8_t* left, const uint8_t* right, const int factor[4]) {
        raw_.swap(raw_before_);
        DepthFinder::Halve(left, factor[1], raw_[0]);
        DepthFinder::Halve(right, factor[2], raw_[1]);
    }

    // notes where the head was for each delay. done as soon as a picture's here, as steamvr doesn't
    // remember far enough back to ask once the next one is
    template <class HeadAt>
    void Ask(HeadAt head_at) {
        before_ = now_;
        now_.ok = true;
        for (int t = 0; t < kTries; t++) now_.ok &= head_at(kFirst + t * kTry, now_.head[t]);
    }

    void Learn(const DepthFinder& d, const CameraCal cal[4], const int factor[4]) {
#ifdef QB_TRANSLATION_TIMING
        if (!now_.ok || !before_.ok) ResetSlide();
#endif
        if (!now_.ok || !before_.ok) return;
        double miss[kTries], mean = 0;
        float spread = 0;
        Pose was[kTries];
        for (int t = 0; t < kTries; t++) {
            was[t] = Between(before_.head[t], now_.head[t]);
            // how much the tries differ in how far the view turns
            spread = std::max({spread, Len(was[0].Dir({0, 0, -1}) - was[t].Dir({0, 0, -1})), Len(was[0].Dir({0, 1, 0}) - was[t].Dir({0, 1, 0}))});
        }
#ifdef QB_TRANSLATION_TIMING
        const bool slide = spread < 0.006f;
        if (!slide || age_ >= 75) ResetSlide();
        if (slide) {
            ++age_;
            // near a reversal, timing changes the predicted shift more than a depth error does
            const Vec a = was[0].Point({}), b = was[kTries - 1].Point({});
            const float change = Len(a - b);
            if (change < 0.002f || Len(a + b) > 4 * change) return;
        }
#else
        if (spread < 0.006f) return;  // a steady head looks the same with any delay
#endif
        for (int t = 0; t < kTries; t++) {
            double sum = 0;
            int cnt = 0;
            for (int c = 1; c <= 2; c++)
                for (int y = 8; y < 42; y += 2)
                    for (int x = 8; x < 49; x += 2) {
                        Vec p = DepthMap::Dir((float)x, (float)y) * (1 / d.map.inv[(size_t)y * DepthMap::kW + x]);
                        float a, b;
                        if (!Look(raw_[c - 1], cal[c], factor[c], p, &a) || !Look(raw_before_[c - 1], cal[c], factor[c], was[t].Point(p), &b)) continue;
                        sum += std::min(std::fabs(a - b), 15.0f), cnt++;
                    }
            if (cnt < 100) return;
            miss[t] = sum / cnt;
            mean += miss[t] / kTries;
        }
        const double weight = std::min(spread * 50, 2.0f);
        // how clear the answer is, judged by the delays around it (32 ms each way)
        const double* low = std::min_element(miss, miss + kTries);
        const int mid = std::clamp((int)(low - miss), 8, kTries - 9);
        const double range = *std::max_element(miss + mid - 8, miss + mid + 9) - *low;
#ifdef QB_TRANSLATION_TIMING
        if (slide) {
            // keep the weaker evidence separate from turns
            for (int t = 0; t < kTries; t++)
                slide_[t] = 0.96 * slide_[t] + (miss[t] - mean) / (0.1 + range);
            double want;
            if (++samples_ >= 10 && Best(slide_, &want) && At(slide_, delay) - At(slide_, want) > 0.02)
                delay += std::clamp(0.15 * (want - delay), -0.001, 0.001);
            return;
        }
#endif
        for (int t = 0; t < kTries; t++) {
            score_[t] = score_[t] * 0.997 + (miss[t] - mean) * weight;
            // evened out, so one fast turn doesn't outvote the slower ones after it
            quick_[t] = quick_[t] * 0.93 + (miss[t] - mean) / (range + 1);
        }
        quick_count_ = quick_count_ * 0.93 + 1;
        seen_++;

        // the real delay can jump by 20 ms and stay there. the careful score takes minutes to come
        // around, so a short one watches for that, and only steps in when it's clearly better
        double want;
        if (quick_count_ > 8 && Best(quick_, &want) && std::fabs(want - delay) > 0.010 &&
            At(quick_, delay) - At(quick_, want) > 0.1 * quick_count_) {
            delay = want;
            std::copy(quick_, quick_ + kTries, score_);
        } else if (seen_ >= 40 && Best(score_, &want)) {
            delay += 0.05 * (want - delay);
        }
    }

#ifdef QB_TRANSLATION_TIMING
    void ResetSlide() {
        std::fill_n(slide_, kTries, 0.0);
        samples_ = age_ = 0;
    }
#endif

private:
    double gap_ = 0, usual_[2] = {NAN, NAN};  // usual delays at full and half rate
    int changed_ = 0;
#ifdef QB_SMOOTH_TIMING
    double applied_ = 0.036;
#endif
#ifdef QB_TRANSLATION_TIMING
    double slide_[kTries]{};
    int samples_ = 0, age_ = 0;
#endif
    struct Heads {
        double head[kTries][3][4]{};
        bool ok = false;
    } now_, before_;
    std::array<std::vector<uint8_t>, 2> raw_, raw_before_;
    double score_[kTries]{}, quick_[kTries]{};
    double quick_count_ = 0;
    int seen_ = 0;

    // the delay with the lowest score, unless that's at either end
    static bool Best(const double (&s)[kTries], double* delay) {
        const int i = (int)(std::min_element(s, s + kTries) - s);
        if (i == 0 || i == kTries - 1) return false;
        const double a = s[i - 1], b = s[i], c = s[i + 1];
        *delay = kFirst + (i + 0.5 * (a - c) / std::max(a - 2 * b + c, 1e-9)) * kTry;
        return true;
    }

    static double At(const double (&s)[kTries], double delay) {
        const double x = std::clamp((delay - kFirst) / kTry, 0.0, kTries - 1.001);
        const int i = (int)x;
        return s[i] + (x - i) * (s[i + 1] - s[i]);
    }

    // a spot's brightness in a half-size picture, averaged over a few pixels
    static bool Look(const std::vector<uint8_t>& img, const CameraCal& cal, int factor, Vec p, float* out) {
        float u, v;
        constexpr int w = DepthFinder::kHalfW, h = DepthFinder::kHalfH;
        if (img.empty() || !DepthFinder::See(cal, factor, p, &u, &v) || u < 10 || v < 10 || u > w - 12 || v > h - 12) return false;
        int iu = (int)u, iv = (int)v, fu = (int)((u - iu) * 256), fv = (int)((v - iv) * 256), sum = 0;
        for (int y = -1; y <= 1; y++) {
            const uint8_t* q = img.data() + (size_t)(iv + y) * w + iu;
            for (int x = -1; x <= 1; x++)
                sum += ((q[x] * (256 - fu) + q[x + 1] * fu) * (256 - fv) + (q[x + w] * (256 - fu) + q[x + w + 1] * fu) * fv) >> 8;
        }
        *out = sum / (9 * 256.0f);
        return true;
    }
};
