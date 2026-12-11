#include "playback/core/exporting/ExportAudioLedger.h"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "testing/test_framework.h"

namespace playback::core::exporting {
namespace {

TEST(ExportAudioLedgerTest, DownmixHandlesNullAndInvalidChannels) {
    std::vector<float> out{1.0f, -1.0f};
    downmixInterleavedToStereo(nullptr, 2, 2, out);
    ASSERT_EQ(out.size(), 6u);
    EXPECT_FLOAT_EQ(out[0], 1.0f);
    EXPECT_FLOAT_EQ(out[1], -1.0f);
    EXPECT_FLOAT_EQ(out[2], 0.0f);
    EXPECT_FLOAT_EQ(out[3], 0.0f);
    EXPECT_FLOAT_EQ(out[4], 0.0f);
    EXPECT_FLOAT_EQ(out[5], 0.0f);

    std::array<float, 2> const sample{0.5f, 0.25f};
    downmixInterleavedToStereo(sample.data(), 1, 0, out);
    ASSERT_EQ(out.size(), 8u);
    EXPECT_FLOAT_EQ(out[6], 0.0f);
    EXPECT_FLOAT_EQ(out[7], 0.0f);

    downmixInterleavedToStereo(sample.data(), 0, 2, out);
    EXPECT_EQ(out.size(), 8u);
}

TEST(ExportAudioLedgerTest, DownmixHandlesMonoAndStereo) {
    std::array<float, 2> const mono{0.25f, -0.75f};
    std::vector<float>         out;
    downmixInterleavedToStereo(mono.data(), 2, 1, out);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_FLOAT_EQ(out[0], 0.25f);
    EXPECT_FLOAT_EQ(out[1], 0.25f);
    EXPECT_FLOAT_EQ(out[2], -0.75f);
    EXPECT_FLOAT_EQ(out[3], -0.75f);

    std::array<float, 4> const stereo{0.1f, 0.2f, -0.3f, 0.4f};
    out.clear();
    downmixInterleavedToStereo(stereo.data(), 2, 2, out);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_FLOAT_EQ(out[0], 0.1f);
    EXPECT_FLOAT_EQ(out[1], 0.2f);
    EXPECT_FLOAT_EQ(out[2], -0.3f);
    EXPECT_FLOAT_EQ(out[3], 0.4f);
}

TEST(ExportAudioLedgerTest, DownmixHandlesSixAndEightChannelsDroppingLfe) {
    constexpr float k = 0.7071f;

    // 6ch: FL, FR, FC, LFE, SL, SR
    std::array<float, 6> const ch6{0.1f, 0.2f, 0.3f, 9.9f, 0.4f, 0.5f};
    std::vector<float>         out;
    downmixInterleavedToStereo(ch6.data(), 1, 6, out);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_NEAR(out[0], 0.1f + k * (0.3f + 0.4f), 1e-6f);
    EXPECT_NEAR(out[1], 0.2f + k * (0.3f + 0.5f), 1e-6f);

    // 8ch: FL, FR, FC, LFE, SL, SR, BL, BR
    std::array<float, 8> const ch8{0.1f, 0.2f, 0.3f, 9.9f, 0.4f, 0.5f, 0.6f, 0.7f};
    out.clear();
    downmixInterleavedToStereo(ch8.data(), 1, 8, out);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_NEAR(out[0], 0.1f + k * (0.3f + 0.4f + 0.6f), 1e-6f);
    EXPECT_NEAR(out[1], 0.2f + k * (0.3f + 0.5f + 0.7f), 1e-6f);

    // Default fallback (>2 and not 6/8): takes first two channels.
    std::array<float, 4> const ch4{0.25f, -0.5f, 0.9f, 0.8f};
    out.clear();
    downmixInterleavedToStereo(ch4.data(), 1, 4, out);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_FLOAT_EQ(out[0], 0.25f);
    EXPECT_FLOAT_EQ(out[1], -0.5f);
}

TEST(ExportAudioLedgerTest, FoldStereoToMonoUsesEqualWeightAndSupportsInPlace) {
    std::vector<float> stereo{1.0f, 0.0f, -0.5f, 0.5f, 0.4f, 0.8f};
    std::vector<float> mono;
    foldStereoToMono(std::span<float const>(stereo), mono);
    ASSERT_EQ(mono.size(), 3u);
    EXPECT_FLOAT_EQ(mono[0], 0.5f);
    EXPECT_FLOAT_EQ(mono[1], 0.0f);
    EXPECT_FLOAT_EQ(mono[2], 0.6f);

    foldStereoToMono(std::span<float const>(stereo), stereo);
    ASSERT_EQ(stereo.size(), 3u);
    EXPECT_FLOAT_EQ(stereo[0], 0.5f);
    EXPECT_FLOAT_EQ(stereo[1], 0.0f);
    EXPECT_FLOAT_EQ(stereo[2], 0.6f);
}

TEST(ExportAudioLedgerTest, IdealSamplesRoundsAcrossCommonFrameRates) {
    ExportAudioLedger ledger;

    ledger.reset(60, 1, true);
    EXPECT_EQ(ledger.idealSamples(1), 800);
    EXPECT_EQ(ledger.idealSamples(60), 48000);
    EXPECT_NEAR(ledger.frameDurationSeconds(), 1.0f / 60.0f, 1e-6f);

    ledger.reset(30, 1, true);
    EXPECT_EQ(ledger.idealSamples(1), 1600);
    EXPECT_EQ(ledger.idealSamples(30), 48000);

    // 29.97fps = 30000 / 1001
    ledger.reset(30000, 1001, true);
    // (1 * 48000 * 1001 + 15000) / 30000 = 48063000 / 30000 = 1602
    EXPECT_EQ(ledger.idealSamples(1), 1602);
    // (5 * 48000 * 1001 + 15000) / 30000 = 240255000 / 30000 = 8008
    EXPECT_EQ(ledger.idealSamples(5), 8008);
    // 30000 frames = 1001 seconds exactly
    EXPECT_EQ(ledger.idealSamples(30000), 48000 * 1001);
}

TEST(ExportAudioLedgerTest, FrameTransitionsHandleFirstFrameDedupAndHardCut) {
    ExportAudioLedger ledger;
    ledger.reset(60, 1, true);

    std::array<float, 4> const preSeek{0.5f, 0.5f, 0.5f, 0.5f};
    ledger.pushCapturedBlock(preSeek.data(), 2, 2);
    EXPECT_EQ(ledger.queuedFrames(), 2);

    EXPECT_EQ(ledger.beginFrame(10, true), AudioFrameTransition::FirstFrame);
    ledger.resetTimelineAfterFirstFrameFlush();
    ledger.commitFrameAccepted(10);
    EXPECT_EQ(ledger.queuedFrames(), 0);
    EXPECT_EQ(ledger.acceptedFrames(), 1);
    EXPECT_EQ(ledger.writtenSamples(), 0);
    EXPECT_EQ(ledger.padDebt(), 0);

    // Duplicate or older frame index is ignored even when hardCut is set.
    EXPECT_EQ(ledger.beginFrame(10, false), AudioFrameTransition::DuplicateIgnored);
    EXPECT_EQ(ledger.beginFrame(9, true), AudioFrameTransition::DuplicateIgnored);
    EXPECT_EQ(ledger.acceptedFrames(), 1);

    EXPECT_EQ(ledger.beginFrame(11, false), AudioFrameTransition::Normal);
    ledger.commitFrameAccepted(11);
    EXPECT_EQ(ledger.acceptedFrames(), 2);

    EXPECT_EQ(ledger.beginFrame(12, true), AudioFrameTransition::HardCut);
    ledger.clearQueuedPcm();
    ledger.resetPadDebt();
    ledger.commitFrameAccepted(12);
    EXPECT_EQ(ledger.acceptedFrames(), 3);
}

TEST(ExportAudioLedgerTest, PadDebtShortfallAndSubsequentPayback) {
    ExportAudioLedger ledger;
    ledger.reset(60, 1, true, 600); // 10 samples per frame

    EXPECT_EQ(ledger.beginFrame(0, false), AudioFrameTransition::FirstFrame);
    ledger.resetTimelineAfterFirstFrameFlush();
    ledger.commitFrameAccepted(0);
    EXPECT_EQ(ledger.samplesNeededForCurrentFrame(), 10);

    // Supply only 4 samples -> shortfall of 6 samples becomes pad debt.
    std::vector<float> const firstBlock{
        0.1f,
        -0.2f,
        0.3f,
        -0.4f,
        0.5f,
        -0.6f,
        0.7f,
        -0.8f,
    };
    ledger.pushCapturedBlock(firstBlock.data(), 4, 2);
    EXPECT_TRUE(ledger.needsMoreSamples(10));

    std::vector<float> out;
    auto const         s1 = ledger.consumeCapturedFrame(10, out);
    EXPECT_EQ(s1.gotSamples, 4);
    EXPECT_EQ(s1.paddedSamples, 6);
    EXPECT_EQ(s1.padTargetTotalSamples, 10u);
    EXPECT_FLOAT_EQ(s1.peak, 0.8f);
    EXPECT_EQ(s1.sqCount, 8);
    EXPECT_EQ(out.size(), 8u);
    EXPECT_EQ(ledger.padDebt(), 6);
    EXPECT_EQ(ledger.writtenSamples(), 10);

    // Next frame needs 10 samples, plus 6 owed debt -> need 16 queued to satisfy.
    EXPECT_EQ(ledger.beginFrame(1, false), AudioFrameTransition::Normal);
    ledger.commitFrameAccepted(1);
    EXPECT_EQ(ledger.samplesNeededForCurrentFrame(), 10);

    std::vector<float> secondBlock(16 * 2, 0.0f);
    for (int i = 0; i < 16; ++i) {
        secondBlock[static_cast<std::size_t>(i * 2)]     = static_cast<float>(i);
        secondBlock[static_cast<std::size_t>(i * 2 + 1)] = static_cast<float>(-i);
    }
    ledger.pushCapturedBlock(secondBlock.data(), 16, 2);
    EXPECT_FALSE(ledger.needsMoreSamples(10));

    auto const s2 = ledger.consumeCapturedFrame(10, out);
    EXPECT_EQ(s2.gotSamples, 10);
    EXPECT_EQ(s2.paddedSamples, 0);
    EXPECT_EQ(s2.padTargetTotalSamples, 0u);
    EXPECT_EQ(ledger.padDebt(), 0);
    EXPECT_EQ(ledger.writtenSamples(), 20);
    ASSERT_EQ(out.size(), 20u);
    // First 6 samples were dropped to pay back debt; output starts at index 6.
    EXPECT_FLOAT_EQ(out[0], 6.0f);
    EXPECT_FLOAT_EQ(out[1], -6.0f);
    EXPECT_FLOAT_EQ(out[18], 15.0f);
    EXPECT_FLOAT_EQ(out[19], -15.0f);
}

TEST(ExportAudioLedgerTest, MonoConsumeFoldsAfterStereoStats) {
    ExportAudioLedger ledger;
    ledger.reset(60, 1, false, 600); // 10 samples per frame, mono

    EXPECT_EQ(ledger.beginFrame(0, false), AudioFrameTransition::FirstFrame);
    ledger.resetTimelineAfterFirstFrameFlush();
    ledger.commitFrameAccepted(0);

    std::array<float, 4> const stereo{1.0f, -1.0f, 0.6f, 0.2f};
    ledger.pushCapturedBlock(stereo.data(), 2, 2);

    std::vector<float> out;
    auto const         slice = ledger.consumeCapturedFrame(2, out);
    EXPECT_EQ(slice.gotSamples, 2);
    EXPECT_EQ(slice.paddedSamples, 0);
    EXPECT_FLOAT_EQ(slice.peak, 1.0f);
    EXPECT_EQ(slice.sqCount, 4);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_FLOAT_EQ(out[0], 0.0f);
    EXPECT_FLOAT_EQ(out[1], 0.4f);
}

TEST(ExportAudioLedgerTest, MutedFrameClearsQueueAndDebtAndAdvancesWritten) {
    ExportAudioLedger ledger;
    ledger.reset(60, 1, true, 600); // 10 samples per frame

    EXPECT_EQ(ledger.beginFrame(0, false), AudioFrameTransition::FirstFrame);
    ledger.resetTimelineAfterFirstFrameFlush();
    ledger.commitFrameAccepted(0);

    // Create pad debt of 10 on frame 0.
    std::vector<float> out;
    (void)ledger.consumeCapturedFrame(10, out);
    EXPECT_EQ(ledger.padDebt(), 10);

    // Queue some samples, then mute frame 1.
    std::array<float, 6> const pcm{0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f};
    ledger.pushCapturedBlock(pcm.data(), 3, 2);
    EXPECT_EQ(ledger.queuedFrames(), 3);

    EXPECT_EQ(ledger.beginFrame(1, false), AudioFrameTransition::Normal);
    ledger.commitFrameAccepted(1);
    int64_t const  need      = ledger.samplesNeededForCurrentFrame();
    uint64_t const padTarget = ledger.consumeMutedFrame(need);
    EXPECT_EQ(padTarget, 20u);
    EXPECT_EQ(ledger.queuedFrames(), 0);
    EXPECT_EQ(ledger.padDebt(), 0);
    EXPECT_EQ(ledger.writtenSamples(), 20);
    EXPECT_EQ(ledger.consumeMutedFrame(0), 0u);
}

TEST(ExportAudioLedgerTest, TailPadTargetAndMaxExtraMixes) {
    ExportAudioLedger ledger;
    ledger.reset(60, 1, true); // 800 samples per frame

    EXPECT_EQ(ledger.tailPadTarget(), 0u);

    EXPECT_EQ(ledger.beginFrame(0, false), AudioFrameTransition::FirstFrame);
    ledger.resetTimelineAfterFirstFrameFlush();
    ledger.commitFrameAccepted(0);
    EXPECT_EQ(ledger.tailPadTarget(), 800u);

    std::vector<float> out;
    (void)ledger.consumeCapturedFrame(800, out);
    EXPECT_EQ(ledger.tailPadTarget(), 0u);

    EXPECT_EQ(ExportAudioLedger::maxExtraMixesFor(800), 1 + kDefaultExtraMixesPerFrame);
    EXPECT_EQ(ExportAudioLedger::maxExtraMixesFor(1600), 3 + kDefaultExtraMixesPerFrame);
    EXPECT_EQ(ExportAudioLedger::maxExtraMixesFor(0), kDefaultExtraMixesPerFrame);
}

} // namespace
} // namespace playback::core::exporting
