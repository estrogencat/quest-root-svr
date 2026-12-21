#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace view_pacing {

constexpr int kGraceMs = 6;

class Buffer {
    std::array<int64_t, 25> offsets_{};
    int index_ = 0;
    int count_ = 0;
    int64_t last_ = 0;

public:
    int64_t Due(int64_t now, int64_t stamp, int64_t freq) {
        if (now - last_ > freq / 2) index_ = count_ = 0;
        last_ = now;
        int64_t due = now;
        if (count_ >= 5) {
            // the clock offset cancels out when comparing deliveries
            auto sorted = offsets_;
            auto mid = sorted.begin() + count_ / 2;
            std::nth_element(sorted.begin(), mid, sorted.begin() + count_);
            due = std::clamp(stamp + *mid + freq * 4 / 1000, now, now + freq / 100);
        }
        offsets_[index_] = now - stamp;
        index_ = (index_ + 1) % 25;
        if (count_ < 25) ++count_;
        return due;
    }
};

}  // namespace view_pacing
