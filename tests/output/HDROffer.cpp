#include <helpers/cm/ColorManagement.hpp>
#include <output/HDROffer.hpp>
#include <render/types.hpp>

#include <gtest/gtest.h>

using namespace std::chrono_literals;
using namespace NColorManagement;
using Monitor::CHDROffer;

static const Time::steady_tp START = Time::steady_tp{} + 1h;

// a PQ description as a client gives it: PQ's range replaces its max_lum (CColorManagementParametricCreator)
static SImageDescription pq(uint32_t max, uint32_t maxCLL = 0, uint32_t masteringMax = 0) {
    return {
        .transferFunction    = CM_TRANSFER_FUNCTION_ST2084_PQ,
        .primariesNameSet    = true,
        .primariesNamed      = CM_PRIMARIES_BT2020,
        .luminances          = {.min = 0, .max = 10000, .reference = 203},
        .masteringLuminances = {.min = 0, .max = masteringMax},
        .maxCLL              = maxCLL,
        .pqDeclaredMax       = max,
    };
}

TEST(HDROffer, APictureAboveWhiteKeepsItToTheEnd) {
    CHDROffer offer;
    EXPECT_FALSE(offer.taken());
    offer.picture(false, START);
    offer.picture(true, START + 1s);
    EXPECT_TRUE(offer.taken());

    // the end screen, then the next video: the output stays, the offer too
    for (const auto after : {2s, 60s, 3600s}) {
        offer.picture(false, START + after);
        EXPECT_TRUE(offer.taken());
        EXPECT_FALSE(offer.ended());
    }
}

TEST(HDROffer, SDRContentEndsItOnce) {
    CHDROffer offer;
    // a client may take the offer late: the trial runs from its first picture
    offer.picture(false, START);
    offer.picture(false, START + CHDROffer::TRIAL - 1ms);
    EXPECT_FALSE(offer.ended());
    offer.picture(false, START + CHDROffer::TRIAL);
    EXPECT_TRUE(offer.ended());
    EXPECT_FALSE(offer.taken());
    offer.picture(false, START + 1h);
    EXPECT_TRUE(offer.ended());
}

TEST(HDROffer, AClientThatShowsHDRUnofferedIsFollowed) {
    CHDROffer offer;
    offer.picture(false, START);
    offer.picture(false, START + CHDROffer::TRIAL);
    offer.picture(true, START + 1h);
    EXPECT_TRUE(offer.taken());
    EXPECT_FALSE(offer.ended());
}

TEST(HDROffer, ANewFullscreenStartsOver) {
    CHDROffer offer;
    offer.picture(false, START);
    offer.picture(false, START + CHDROffer::TRIAL);
    offer.reset();
    EXPECT_FALSE(offer.ended());
    offer.picture(false, START + 1h);
    EXPECT_FALSE(offer.ended());
    offer.picture(false, START + 1h + CHDROffer::TRIAL);
    EXPECT_TRUE(offer.ended());
}

// SDR pictures from FROM to TO, a video's
static void play(CHDROffer& offer, Time::steady_tp from, Time::steady_tp to) {
    for (; from < to; from += 42ms)
        offer.commit(false, from);
}

TEST(HDROffer, AGapInThePicturesOffersItAgain) {
    CHDROffer offer;
    offer.picture(false, START);
    const auto ENDED = START + CHDROffer::TRIAL;
    offer.picture(false, ENDED);
    // the client's last picture in HDR, the switch of its buffers, then SDR
    offer.commit(true, ENDED + 10ms);
    play(offer, ENDED + 1s, ENDED + 60s);
    EXPECT_TRUE(offer.ended());

    // the ad ends, the video starts: the trial runs from the first picture in HDR, as the first one did
    const auto NEXT = ENDED + 60s + CHDROffer::GAP;
    offer.commit(false, NEXT);
    EXPECT_FALSE(offer.ended());
    offer.picture(false, NEXT + 1s);
    offer.picture(false, NEXT + 1s + CHDROffer::TRIAL - 1ms);
    EXPECT_FALSE(offer.ended());
    offer.picture(false, NEXT + 1s + CHDROffer::TRIAL);
    EXPECT_TRUE(offer.ended());
}

TEST(HDROffer, AGapSoonAfterATrialWaits) {
    CHDROffer offer;
    offer.picture(false, START);
    const auto ENDED = START + CHDROffer::TRIAL;
    offer.picture(false, ENDED);

    // a bumper of 5 s, then the video
    play(offer, ENDED, ENDED + 3s);
    play(offer, ENDED + 4s, ENDED + CHDROffer::REST);
    EXPECT_TRUE(offer.ended());
    offer.commit(false, ENDED + CHDROffer::REST);
    EXPECT_FALSE(offer.ended());
    offer.picture(true, ENDED + CHDROffer::REST + 1s);
    EXPECT_TRUE(offer.taken());

    // HDR pictures that stop and go on stay in HDR
    offer.commit(false, START + 1h);
    offer.picture(false, START + 1h);
    EXPECT_TRUE(offer.taken());
}

// a page that draws now and then: each picture follows a gap, and none goes on
TEST(HDROffer, SparsePicturesStayInSDR) {
    CHDROffer offer;
    offer.picture(false, START);
    const auto ENDED = START + CHDROffer::TRIAL;
    offer.picture(false, ENDED);
    auto at = ENDED;
    for (; at < ENDED + 120s; at += CHDROffer::GAP + 100ms) {
        offer.commit(false, at);
        // a short animation each time
        play(offer, at, at + CHDROffer::STEADY / 2);
        at += CHDROffer::STEADY / 2;
        ASSERT_TRUE(offer.ended());
    }

    // then a video
    play(offer, at, at + CHDROffer::STEADY - 1ms);
    EXPECT_TRUE(offer.ended());
    offer.commit(false, at + CHDROffer::STEADY);
    EXPECT_FALSE(offer.ended());
}

TEST(HDROffer, ThePeakAContentDeclares) {
    // Chromium 159: an SDR page and a video of 1000 nits; 158: either
    EXPECT_FLOAT_EQ(pq(203, 203, 203).peakAboveWhite(), 0);
    EXPECT_FLOAT_EQ(pq(1000, 1000, 1000).peakAboveWhite(), 1000);
    EXPECT_FLOAT_EQ(pq(1000, 203).peakAboveWhite(), 1000);
    // a player that sends a clip's metadata alone, or nothing
    EXPECT_FLOAT_EQ(pq(0, 600, 4000).peakAboveWhite(), 600);
    EXPECT_FLOAT_EQ(pq(0, 0, 4000).peakAboveWhite(), 4000);
    EXPECT_FLOAT_EQ(pq(0).peakAboveWhite(), 10000);
    EXPECT_FLOAT_EQ(SCRGB_IMAGE_DESCRIPTION->value().peakAboveWhite(), 10000);
    EXPECT_FLOAT_EQ(DEFAULT_SRGB_IMAGE_DESCRIPTION->value().peakAboveWhite(), 0);
}

TEST(HDROffer, TheOutputSaysHDRWithNoHeadroom) {
    // what a browser reads: the target's max over the reference, above 1 for dynamic-range: high
    const auto desc = withoutHeadroom(pq(0, 1600, 3093));
    EXPECT_EQ(desc.transferFunction, CM_TRANSFER_FUNCTION_ST2084_PQ);
    EXPECT_GT(desc.masteringLuminances.max, desc.luminances.reference);
    EXPECT_LT(sc<float>(desc.masteringLuminances.max) / desc.luminances.reference, 1.01F);
    EXPECT_EQ(desc.luminances.max, desc.masteringLuminances.max);
    EXPECT_EQ(desc.maxCLL, 0U);

    // whatever the brightness made of the ceiling: the clients hear nothing of it
    EXPECT_EQ(CImageDescription::from(desc), CImageDescription::from(withoutHeadroom(pq(0, 1600, 650))));
}

// the first pictures of a fullscreen SDR page come in PQ, the output in SDR: the codes are the SDR page's
TEST(HDROffer, SDRContentInPQKeepsItsCodes) {
    const auto SOURCE = CImageDescription::from(pq(203, 203, 203));
    const auto TARGET = CImageDescription::from(
        SImageDescription{.transferFunction = CM_TRANSFER_FUNCTION_GAMMA22, .primariesNameSet = true, .primariesNamed = CM_PRIMARIES_BT2020, .primaries = NColorPrimaries::BT2020});
    const auto MIN = TARGET->value().getTFMinLuminance();
    // getCMSettings()'s, its black mapped
    const Render::SCMSettings SETTINGS = {
        .sourceTF   = CM_TRANSFER_FUNCTION_ST2084_PQ,
        .targetTF   = CM_TRANSFER_FUNCTION_GAMMA22,
        .srcTFRange = {.min = MIN, .max = mapBlackAndRefWhite(SOURCE->value().getTFMinLuminance(), SOURCE->value().getTFMaxLuminance(), 203, MIN, 80)},
        .dstTFRange = {.min = MIN, .max = TARGET->value().getTFMaxLuminance()},
    };

    for (int code = 0; code < 256; code++) {
        // the browser's: gamma 2.2, white at 203 nits, PQ in 10 bits
        const double Y   = std::pow(std::pow(code / 255.0, 2.2) * 203 / 10000, 0.1593017578125);
        const double PQ  = std::round(std::pow((0.8359375 + 18.8515625 * Y) / (1 + 18.6875 * Y), 78.84375) * 1023) / 1023;
        const auto   OUT = convertColor(RGBAColor{{.r = PQ, .g = PQ, .b = PQ, .a = 1.0}}, SOURCE, TARGET, SETTINGS);
        EXPECT_NEAR(OUT.c.g * 255, code, 1.0);
    }
}
