#include "../host/media/SteadyRate.h"
#include <cstdio>
using tv::SteadyRate;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

int main() {
    constexpr int64_t kFrame = 166666, kStill = 2500000;
    constexpr int kRate = 18000000;
    int changes = 0, last = 0;
    SteadyRate rate;
    const auto next = [&](int target, int64_t duration, bool still) {
        const int now = rate.next(target, duration, kFrame, still);
        changes += now != last;
        return last = now;
    };

    // The estimate wobbles while the picture moves.
    for (int i = 0; i < 600; ++i) CHECK(next(kRate + (i % 7 - 3) * 300000, kFrame, false) == last);
    CHECK(changes == 1);
    // A desktop with a blinking cursor: one change, to the larger rate.
    changes = 0;
    for (int i = 0; i < 100; ++i) {
        next(kRate, kFrame, false);
        for (const int64_t still : {350000LL, 500000LL, 700000LL, 950000LL}) next(kRate, still, true);
    }
    CHECK(changes == 1 && last == 4 * kRate);
    // A short gap in a movement is no stop.
    for (int i = 0; i < 10; ++i) next(kRate, kFrame, false);
    CHECK(last < 2 * kRate);
    changes = 0;
    for (int i = 0; i < 50; ++i) { next(kRate, 350000, true); next(kRate, kFrame, false); }
    CHECK(changes == 0);
    // What the line loses counts at once, what it gains once it adds up.
    CHECK(next(kRate / 2, kFrame, false) == kRate / 2);
    int target = kRate / 2;
    changes = 0;
    while (target < kRate) next(target += target / 50, kFrame, false);
    CHECK(changes >= 3 && changes <= 5 && last > kRate * 85 / 100);
    // Never beyond what an encoder takes, nor below a target that is higher.
    for (int i = 0; i < 5; ++i) next(50000000, kStill, true);
    CHECK(last == 100000000);
    std::puts("test_steady_rate: PASS");
    return 0;
}
