#include "playback/exporting/AlphaKey.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportPauseClock.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/exporting/TransparentBackground.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

using std::chrono::seconds;

constexpr uint32_t Key = 0x00FF00;

using Pixel = std::array<uint8_t, 4>;

// Source pixels are given as RGBA; bgra stores them swizzled the way a B8G8R8A8 swap chain would.
std::vector<Pixel> keyDownsample(
    std::vector<Pixel> const& source,
    uint32_t                  width,
    uint32_t                  height,
    uint32_t                  targetWidth,
    uint32_t                  targetHeight,
    bool                      bgra = false
) {
    std::vector<uint8_t> bytes;
    for (auto const& pixel : source) {
        if (bgra) bytes.insert(bytes.end(), {pixel[2], pixel[1], pixel[0], pixel[3]});
        else bytes.insert(bytes.end(), pixel.begin(), pixel.end());
    }
    std::vector<uint8_t> output(static_cast<std::size_t>(targetWidth) * targetHeight * 4, 0xCD);
    keyDownsampleRows(
        bytes.data(),
        width,
        height,
        width * 4,
        bgra,
        Key,
        output.data(),
        targetWidth,
        targetHeight,
        0,
        targetHeight
    );
    std::vector<Pixel> pixels;
    for (std::size_t i = 0; i < output.size(); i += 4) {
        pixels.push_back({output[i], output[i + 1], output[i + 2], output[i + 3]});
    }
    return pixels;
}

constexpr Pixel Sky{0, 255, 0, 255};
constexpr Pixel Red{200, 10, 20, 255};
constexpr Pixel Blue{10, 20, 240, 255};

TEST(ExportPauseTest, TransitionsExportPauseStateAcrossPauseResumeAndCancel) {
    using S = ExportState;
    EXPECT_TRUE(canPauseExport(S::Running));
    for (auto state :
         {S::Idle, S::Preparing, S::Paused, S::Finalizing, S::Cancelling, S::Completed, S::Cancelled, S::Faulted}) {
        EXPECT_FALSE(canPauseExport(state));
    }
    EXPECT_TRUE(canResumeExport(S::Paused));
    for (auto state :
         {S::Idle, S::Preparing, S::Running, S::Finalizing, S::Cancelling, S::Completed, S::Cancelled, S::Faulted}) {
        EXPECT_FALSE(canResumeExport(state));
    }
    // A paused export keeps the editor locked and stays cancellable.
    EXPECT_TRUE(isExportActive(S::Paused));
    EXPECT_TRUE(isExportActive(S::Running));
    EXPECT_TRUE(isExportActive(S::Cancelling));
    EXPECT_FALSE(isExportActive(S::Completed));
    EXPECT_FALSE(isExportActive(S::Cancelled));
    EXPECT_FALSE(isExportActive(S::Faulted));
    EXPECT_FALSE(isExportActive(S::Idle));
}

TEST(ExportPauseTest, ExcludesPausedIntervalsFromActiveElapsedTime) {
    ExportPauseClock::TimePoint const t0{};
    ExportPauseClock                  clock{t0};
    EXPECT_TRUE(clock.activeElapsed(t0 + seconds(10)) == seconds(10));

    clock.setPaused(true, t0 + seconds(10));
    EXPECT_TRUE(clock.isPaused());
    EXPECT_TRUE(clock.activeElapsed(t0 + seconds(25)) == seconds(10));
    // Mirroring the same state every frame must not move the pause start.
    clock.setPaused(true, t0 + seconds(30));
    EXPECT_TRUE(clock.activeElapsed(t0 + seconds(40)) == seconds(10));

    clock.setPaused(false, t0 + seconds(40));
    EXPECT_FALSE(clock.isPaused());
    EXPECT_TRUE(clock.activeElapsed(t0 + seconds(45)) == seconds(15));
    clock.setPaused(false, t0 + seconds(50));
    EXPECT_TRUE(clock.activeElapsed(t0 + seconds(50)) == seconds(20));

    clock.setPaused(true, t0 + seconds(50));
    clock.setPaused(false, t0 + seconds(80));
    EXPECT_TRUE(clock.activeElapsed(t0 + seconds(90)) == seconds(30));

    clock.reset(t0 + seconds(100));
    EXPECT_FALSE(clock.isPaused());
    EXPECT_TRUE(clock.activeElapsed(t0 + seconds(105)) == seconds(5));
}

TEST(ExportPauseTest, ComputesSpeedAndRemainingTimeUsingActiveElapsedTime) {
    // 300 frames in 10 unpaused seconds, with a 60 s pause in the middle, is still 30 frames/s.
    ExportPauseClock::TimePoint const t0{};
    ExportPauseClock                  clock{t0};
    auto const                        firstFrameActive = clock.activeElapsed(t0 + seconds(2));
    clock.setPaused(true, t0 + seconds(7));
    clock.setPaused(false, t0 + seconds(67));
    auto const   span = std::chrono::duration<double>(clock.activeElapsed(t0 + seconds(72)) - firstFrameActive).count();
    double const speed  = 300.0 / span;
    double const remain = 600.0 / speed;
    EXPECT_EQ(span, 10.0);
    EXPECT_EQ(speed, 30.0);
    EXPECT_EQ(remain, 20.0);
}

TEST(ExportPauseTest, ClampsActiveElapsedTimeToZeroWhenClockMovesBackward) {
    ExportPauseClock::TimePoint const t0{};
    ExportPauseClock                  clock{t0 + seconds(10)};
    EXPECT_TRUE(clock.activeElapsed(t0) == ExportPauseClock::Duration::zero());
    clock.setPaused(true, t0 + seconds(20));
    clock.setPaused(false, t0 + seconds(15));
    EXPECT_TRUE(clock.activeElapsed(t0 + seconds(20)) == seconds(10));
}

TEST(TransparentExportTest, MatchesTransparentBackgroundColorKeyWithinTolerance) {
    EXPECT_TRUE(matchesAlphaKey(0, 255, 0, Key));
    EXPECT_FALSE(matchesAlphaKey(6, 229, 1, Key));
    EXPECT_FALSE(matchesAlphaKey(0, 254, 0, Key));
    EXPECT_FALSE(matchesAlphaKey(1, 255, 0, Key));
    EXPECT_TRUE(matchesAlphaKey(0x12, 0x34, 0x56, 0x123456));
    EXPECT_EQ(AlphaKeyTolerance, 0u);
}

TEST(TransparentExportTest, AppliesHardAlphaKeyAtFullResolution) {
    auto const out = keyDownsample(
        {
            Sky,
            Red,
            Pixel{6, 229, 1, 255},
            Sky,
    },
        2,
        2,
        2,
        2
    );
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(out[0], (Pixel{0, 0, 0, 0}));
    EXPECT_EQ(out[1], Red);
    EXPECT_EQ(out[2], (Pixel{6, 229, 1, 255}));
    EXPECT_EQ(out[3], (Pixel{0, 0, 0, 0}));
}

TEST(TransparentExportTest, ComputesPartialAlphaFromSupersampledBlockFootprints) {
    // 2x: one output pixel per 2x2 block.
    auto const allSky = keyDownsample({Sky, Sky, Sky, Sky}, 2, 2, 1, 1);
    ASSERT_EQ(allSky.size(), 1u);
    EXPECT_EQ(allSky[0], (Pixel{0, 0, 0, 0}));

    auto const allRed = keyDownsample({Red, Red, Red, Red}, 2, 2, 1, 1);
    ASSERT_EQ(allRed.size(), 1u);
    EXPECT_EQ(allRed[0], Red);

    // The colour ignores the key samples, so an edge is red at partial alpha instead of a red-green mix.
    auto const edge = keyDownsample({Sky, Red, Red, Red}, 2, 2, 1, 1);
    ASSERT_EQ(edge.size(), 1u);
    EXPECT_EQ(edge[0], (Pixel{200, 10, 20, 191}));

    auto const half = keyDownsample({Sky, Red, Sky, Red}, 2, 2, 1, 1);
    ASSERT_EQ(half.size(), 1u);
    EXPECT_EQ(half[0], (Pixel{200, 10, 20, 128}));

    auto const quarter = keyDownsample({Sky, Sky, Sky, Blue}, 2, 2, 1, 1);
    ASSERT_EQ(quarter.size(), 1u);
    EXPECT_EQ(quarter[0], (Pixel{10, 20, 240, 64}));

    auto const mixed = keyDownsample({Sky, Red, Blue, Sky}, 2, 2, 1, 1);
    ASSERT_EQ(mixed.size(), 1u);
    EXPECT_EQ(mixed[0], (Pixel{105, 15, 130, 128}));

    // 3x and a non-square layout keep each block separate.
    std::vector<Pixel> wide(6 * 3, Sky);
    wide[3]           = Red;
    auto const blocks = keyDownsample(wide, 6, 3, 2, 1);
    ASSERT_EQ(blocks.size(), 2u);
    EXPECT_EQ(blocks[0], (Pixel{0, 0, 0, 0}));
    EXPECT_EQ(blocks[1], (Pixel{200, 10, 20, 28}));
}

TEST(TransparentExportTest, SwizzlesBgraSourcePixelsBeforeKeyingAndDownsampling) {
    auto const out = keyDownsample({Sky, Red, Red, Red}, 2, 2, 1, 1, true);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0], (Pixel{200, 10, 20, 191}));

    // A BGRA pixel whose raw bytes read 00 FF 00 is still the key.
    auto const sky = keyDownsample({Sky}, 1, 1, 1, 1, true);
    ASSERT_EQ(sky.size(), 1u);
    EXPECT_EQ(sky[0], (Pixel{0, 0, 0, 0}));
}

TEST(TransparentExportTest, SelectsTransparencyPipelineModeFromConfigFlags) {
    using B = TransparentBackgroundBlock;
    EXPECT_EQ(transparentBackgroundBlock({true, true, true}), B::None);
    EXPECT_EQ(transparentBackgroundBlock({false, true, true}), B::Renderer);
    EXPECT_EQ(transparentBackgroundBlock({false, false, false}), B::Renderer);
    EXPECT_EQ(transparentBackgroundBlock({true, false, true}), B::SkyInactive);
    EXPECT_EQ(transparentBackgroundBlock({true, false, false}), B::SkyInactive);
    EXPECT_EQ(transparentBackgroundBlock({true, true, false}), B::FormatWithoutAlpha);

    EXPECT_EQ(transparentKeyColor(false, 0x123456), DefaultTransparentKeyColor);
    EXPECT_EQ(transparentKeyColor(true, 0x123456), 0x123456u);
    EXPECT_EQ(transparentKeyColor(true, 0xFF00FF00u), 0x00FF00u);
}

TEST(TransparentExportTest, BuildsFfmpegAlphaEncodingArguments) {
    ExportSettings prores;
    prores.container             = ExportContainer::Mov;
    prores.videoCodec            = ExportVideoCodec::ProRes;
    prores.transparentBackground = true;
    auto const proresMov         = buildVideoEncoderPlan(prores, "prores_ks");
    EXPECT_EQ(proresMov.encoderName, "prores_ks");
    EXPECT_EQ(proresMov.profile, 4);
    EXPECT_EQ(proresMov.pixelFormatName, "yuva444p10le");
    EXPECT_FALSE(proresMov.muxerOptions.empty());
    EXPECT_EQ(proresMov.muxerOptions[0].key, "movflags");
    EXPECT_EQ(proresMov.muxerOptions[0].value, "+faststart");

    prores.container     = ExportContainer::Mkv;
    auto const proresMkv = buildVideoEncoderPlan(prores, "prores_ks");
    EXPECT_EQ(proresMkv.encoderName, "prores_ks");
    EXPECT_EQ(proresMkv.profile, 4);
    EXPECT_EQ(proresMkv.pixelFormatName, "yuva444p10le");
    EXPECT_TRUE(proresMkv.muxerOptions.empty());

    ExportSettings vp9;
    vp9.container             = ExportContainer::WebM;
    vp9.videoCodec            = ExportVideoCodec::Vp9;
    vp9.transparentBackground = true;
    auto const vp9Plan        = buildVideoEncoderPlan(vp9, "libvpx-vp9");
    EXPECT_EQ(vp9Plan.encoderName, "libvpx-vp9");
    EXPECT_EQ(vp9Plan.pixelFormatName, "yuva420p");

    ExportSettings png;
    png.container             = ExportContainer::PngSequence;
    png.videoCodec            = ExportVideoCodec::Png;
    png.transparentBackground = true;
    auto const pngPlan        = buildVideoEncoderPlan(png, "png");
    EXPECT_EQ(pngPlan.encoderName, "png");
    EXPECT_EQ(pngPlan.pixelFormatName, "rgba");

    // Formats without alpha keep their opaque pixel format even when the option is on.
    ExportSettings h264;
    h264.transparentBackground = true;
    EXPECT_FALSE(supportsAlpha(h264.container, h264.videoCodec));
    EXPECT_EQ(buildVideoEncoderPlan(h264, "libx264").pixelFormatName, "yuv420p");
}

} // namespace
} // namespace playback::exporting
