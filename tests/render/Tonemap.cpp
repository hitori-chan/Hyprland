#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>

#include <render/shaders/glsl/eetf.glsl>

static float encodePQ(double nits) {
    const double E = std::pow(nits / 10000.0, 0.1593017578125);
    return std::pow((0.8359375 + 18.8515625 * E) / (1.0 + 18.6875 * E), 78.84375);
}

static double decodePQ(double code) {
    const double E = std::pow(code, 1.0 / 78.84375);
    return 10000.0 * std::pow(std::max(E - 0.8359375, 0.0) / (18.8515625 - 18.6875 * E), 1.0 / 0.1593017578125);
}

static double tonemapNits(double nits, double srcMax, double dstMax) {
    return decodePQ(eetf(encodePQ(nits), encodePQ(srcMax), encodePQ(dstMax)));
}

// SDR white at 203 cd/m², a panel of 1600 cd/m² with its SDR white at 105, 200 and 500
static constexpr std::array<double, 3> DST_PEAKS = {3093, 1624, 650};
static constexpr std::array<double, 3> SRC_PEAKS = {1000, 4000, 10000};

TEST(Tonemap, KeepsWhatTheTargetShows) {
    for (const auto dstMax : DST_PEAKS) {
        for (const auto srcMax : SRC_PEAKS) {
            if (srcMax <= dstMax)
                continue;
            for (const auto nits : {1.0, 10.0, 50.0, 100.0})
                EXPECT_NEAR(tonemapNits(nits, srcMax, dstMax), nits, nits * 0.001);

            // SDR white is not dimmed by the clip's peak
            EXPECT_NEAR(tonemapNits(203, srcMax, dstMax), 203, 203 * 0.02);
        }
    }
}

TEST(Tonemap, RollsHighlightsOff) {
    EXPECT_NEAR(tonemapNits(1000, 4000, 3093), 1000, 1);
    EXPECT_NEAR(tonemapNits(4000, 10000, 3093), 2853, 5);
    EXPECT_NEAR(tonemapNits(1000, 4000, 1624), 1000, 1);
    EXPECT_NEAR(tonemapNits(2000, 4000, 1624), 1529, 5);
    EXPECT_NEAR(tonemapNits(1000, 4000, 650), 577, 2);
    EXPECT_NEAR(tonemapNits(2000, 4000, 650), 640, 2);
}

TEST(Tonemap, RisesToTheTargetsPeak) {
    for (const auto dstMax : DST_PEAKS) {
        for (const auto srcMax : SRC_PEAKS) {
            if (srcMax <= dstMax)
                continue;

            const float src = encodePQ(srcMax), dst = encodePQ(dstMax);
            float       last = 0;
            for (int code = 1; code <= 1023; ++code) {
                const float in = code / 1023.F, out = eetf(in, src, dst);
                EXPECT_GE(out, last);
                EXPECT_LE(out - last, 1 / 1023.F + 0.00001F);
                EXPECT_LE(out, std::min(in, dst) + 0.00001F);
                last = out;
            }
            EXPECT_FLOAT_EQ(eetf(src, src, dst), dst);
            EXPECT_FLOAT_EQ(eetf(1, src, dst), dst);
        }
    }
}
