#pragma once
#include <algorithm>
#include <cstdint>

namespace tv {

// The bitrate to give a hardware encoder. AMD's start their rate control over with every change, and
// one that is told a new rate every few frames stays at its worst quality with next to no data sent.
// So small changes wait until they add up, and a picture that stands still gets its larger rate once,
// not one for every frame. Measured on AMD; on the others it only saves calls.
class SteadyRate {
public:
    // Still frames come at a fraction of the frame rate, so each may take more. 1 = leave the rate.
    explicit SteadyRate(int boost = 4) : boost_(boost) {}

    // Duration and frame are the time this frame stands for and the time of one at full speed.
    int next(int target, int64_t duration, int64_t frame, bool still) {
        if (!still) {
            if (++moving_ >= kMovingFrames) boosted_ = false;
        } else {
            moving_ = 0;
            if (duration >= kStillFrames * frame) boosted_ = true;
        }
        const int wanted = boosted_
            ? static_cast<int>(std::max<int64_t>(target, std::min<int64_t>(int64_t{target} * boost_, kBoostMax)))
            : target;
        if (applied_ <= 0 || int64_t{wanted} * 100 <= int64_t{applied_} * (100 - kLess) ||
            int64_t{wanted} * 100 >= int64_t{applied_} * (100 + kMore)) applied_ = wanted;
        return applied_;
    }

private:
    static constexpr int kLess = 8, kMore = 15; // Percent. Too much for the line is worse than too little.
    static constexpr int kMovingFrames = 3;     // A blinking cursor is no movement.
    static constexpr int kStillFrames = 4;
    static constexpr int64_t kBoostMax = 100000000;
    int boost_;
    int applied_ = 0;
    int moving_ = 0;
    bool boosted_ = false;
};

} // namespace tv
