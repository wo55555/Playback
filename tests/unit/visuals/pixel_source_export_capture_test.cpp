#include "playback/visuals/FramePixelBufferPool.h"
#include "playback/visuals/PixelSourceExportCapture.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

#include "testing/test_framework.h"

namespace {

constexpr uint32_t kWidth  = 2;
constexpr uint32_t kHeight = 2;

playback::visuals::FrameTicket ticket(uint64_t frameIndex) {
    playback::visuals::FrameTicket value;
    value.frameIndex     = frameIndex;
    value.ptsNumerator   = static_cast<int64_t>(frameIndex);
    value.ptsDenominator = 1;
    return value;
}

std::vector<uint8_t> solidRgba(uint8_t red, uint8_t green, uint8_t blue, uint8_t alpha) {
    std::vector<uint8_t> rgba(static_cast<size_t>(kWidth) * kHeight * 4);
    for (size_t offset = 0; offset < rgba.size(); offset += 4) {
        rgba[offset]     = red;
        rgba[offset + 1] = green;
        rgba[offset + 2] = blue;
        rgba[offset + 3] = alpha;
    }
    return rgba;
}

struct FakePixels {
    bool                 fail{};
    uint32_t             width{kWidth};
    uint32_t             height{kHeight};
    std::vector<uint8_t> rgba{solidRgba(1, 2, 3, 255)};
    int                  reads{};

    bool read(uint32_t& outWidth, uint32_t& outHeight, std::vector<uint8_t>& outRgba) {
        ++reads;
        if (fail) return false;
        outWidth  = width;
        outHeight = height;
        outRgba   = rgba;
        return true;
    }
};

playback::visuals::PixelSourceExportCapture captureOf(FakePixels& source) {
    return playback::visuals::PixelSourceExportCapture(
        [&source](uint32_t& width, uint32_t& height, std::vector<uint8_t>& rgba) {
            return source.read(width, height, rgba);
        }
    );
}

} // namespace

TEST(PixelSourceExportCaptureTest, OpenReportsActiveStatus) {
    FakePixels source;
    auto       capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 1, std::nullopt));

    auto const status = capture.exportCaptureStatus();
    EXPECT_EQ(status.state, playback::visuals::FrameTapState::Active);
    EXPECT_EQ(status.error, playback::visuals::FrameTapError::None);
    EXPECT_EQ(status.bufferedFrames, 0u);
    EXPECT_EQ(status.inFlightFrames, 0u);
    EXPECT_FALSE(status.armed);
    EXPECT_TRUE(capture.canCaptureSubmittedScene());
}

TEST(PixelSourceExportCaptureTest, ArmThenFrameReadyDeliversFrameWithMatchingTicket) {
    FakePixels source;
    source.rgba  = solidRgba(9, 8, 7, 255);
    auto capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 1, std::nullopt));
    auto const armed = ticket(7);
    ASSERT_TRUE(capture.armExportCapture(armed));
    EXPECT_TRUE(capture.exportCaptureStatus().armed);

    capture.onFrameReady();

    EXPECT_EQ(source.reads, 1);
    auto const status = capture.exportCaptureStatus();
    EXPECT_EQ(status.state, playback::visuals::FrameTapState::Active);
    EXPECT_EQ(status.bufferedFrames, 1u);
    EXPECT_EQ(status.inFlightFrames, 0u);
    EXPECT_FALSE(status.armed);

    auto frame = capture.collectExportFrame({});
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->ticket.frameIndex, armed.frameIndex);
    EXPECT_EQ(frame->ticket.ptsNumerator, armed.ptsNumerator);
    EXPECT_EQ(frame->ticket.ptsDenominator, armed.ptsDenominator);
    EXPECT_EQ(frame->width, kWidth);
    EXPECT_EQ(frame->height, kHeight);
    EXPECT_EQ(frame->rowPitch, kWidth * 4);
    EXPECT_EQ(frame->pixelFormat, playback::visuals::FramePixelFormat::Rgba8);
    EXPECT_FALSE(frame->alphaKeyed);
    ASSERT_EQ(frame->pixels.size(), source.rgba.size());
    EXPECT_EQ(static_cast<uint8_t>(frame->pixels[0]), 9);
    EXPECT_EQ(static_cast<uint8_t>(frame->pixels[1]), 8);
    EXPECT_EQ(static_cast<uint8_t>(frame->pixels[2]), 7);
    playback::visuals::framePixelBufferPool().release(std::move(frame->pixels));
}

TEST(PixelSourceExportCaptureTest, NotArmedFrameReadyDoesNotRead) {
    FakePixels source;
    auto       capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 1, std::nullopt));

    capture.onFrameReady();

    EXPECT_EQ(source.reads, 0);
    EXPECT_FALSE(capture.collectExportFrame({}).has_value());
    EXPECT_EQ(capture.exportCaptureStatus().bufferedFrames, 0u);
}

TEST(PixelSourceExportCaptureTest, CapacityBlocksSecondArm) {
    FakePixels source;
    auto       capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(1, 1, std::nullopt));
    ASSERT_TRUE(capture.armExportCapture(ticket(1)));
    capture.onFrameReady();
    EXPECT_EQ(capture.exportCaptureStatus().bufferedFrames, 1u);

    EXPECT_FALSE(capture.armExportCapture(ticket(2)));
    EXPECT_FALSE(capture.exportCaptureStatus().armed);
    auto const readsAfterFull = source.reads;
    capture.onFrameReady();
    EXPECT_EQ(source.reads, readsAfterFull);

    auto first = capture.collectExportFrame({});
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->ticket.frameIndex, 1u);
    playback::visuals::framePixelBufferPool().release(std::move(first->pixels));
    EXPECT_EQ(capture.exportCaptureStatus().state, playback::visuals::FrameTapState::Active);
    ASSERT_TRUE(capture.armExportCapture(ticket(2)));
}

TEST(PixelSourceExportCaptureTest, CollectWithoutFrameTimesOut) {
    FakePixels source;
    auto       capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 1, std::nullopt));
    ASSERT_TRUE(capture.armExportCapture(ticket(3)));

    auto const started = std::chrono::steady_clock::now();
    auto const frame   = capture.collectExportFrame(std::chrono::milliseconds(20));
    auto const elapsed = std::chrono::steady_clock::now() - started;

    EXPECT_FALSE(frame.has_value());
    EXPECT_GE(elapsed, std::chrono::milliseconds(20));
    EXPECT_TRUE(capture.exportCaptureStatus().armed);
    EXPECT_EQ(source.reads, 0);
}

TEST(PixelSourceExportCaptureTest, ReadFailureReportsFault) {
    FakePixels source;
    source.fail  = true;
    auto capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 1, std::nullopt));
    ASSERT_TRUE(capture.armExportCapture(ticket(4)));

    capture.onFrameReady();

    EXPECT_EQ(source.reads, 1);
    auto const status = capture.exportCaptureStatus();
    EXPECT_EQ(status.state, playback::visuals::FrameTapState::Faulted);
    EXPECT_EQ(status.error, playback::visuals::FrameTapError::MapFailed);
    EXPECT_FALSE(status.message.empty());
    EXPECT_FALSE(status.armed);
    EXPECT_FALSE(capture.collectExportFrame({}).has_value());
    EXPECT_FALSE(capture.armExportCapture(ticket(5)));
}

TEST(PixelSourceExportCaptureTest, AlphaKeyFlagCarriedToFrame) {
    FakePixels source;
    source.rgba  = solidRgba(10, 20, 30, 255);
    auto capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 2, 0x0A141Eu));
    ASSERT_TRUE(capture.armExportCapture(ticket(6)));

    capture.onFrameReady();

    auto frame = capture.collectExportFrame({});
    ASSERT_TRUE(frame.has_value());
    EXPECT_TRUE(frame->alphaKey.has_value());
    EXPECT_EQ(*frame->alphaKey, 0x0A141Eu);
    EXPECT_TRUE(frame->alphaKeyed);
    ASSERT_GE(frame->pixels.size(), 4u);
    EXPECT_EQ(static_cast<uint8_t>(frame->pixels[3]), 0);
    playback::visuals::framePixelBufferPool().release(std::move(frame->pixels));
}

TEST(PixelSourceExportCaptureTest, CloseDropsPending) {
    FakePixels source;
    auto       capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 1, std::nullopt));
    ASSERT_TRUE(capture.armExportCapture(ticket(8)));
    capture.onFrameReady();
    ASSERT_EQ(capture.exportCaptureStatus().bufferedFrames, 1u);

    capture.closeExportCapture();

    auto const status = capture.exportCaptureStatus();
    EXPECT_EQ(status.state, playback::visuals::FrameTapState::Idle);
    EXPECT_EQ(status.bufferedFrames, 0u);
    EXPECT_FALSE(capture.collectExportFrame(std::chrono::milliseconds(1)).has_value());
    EXPECT_FALSE(capture.armExportCapture(ticket(9)));
    auto const readsAfterClose = source.reads;
    capture.onFrameReady();
    EXPECT_EQ(source.reads, readsAfterClose);
}

TEST(PixelSourceExportCaptureTest, ReopenResetsState) {
    FakePixels source;
    source.fail  = true;
    auto capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 1, 0x112233u));
    ASSERT_TRUE(capture.armExportCapture(ticket(1)));
    capture.onFrameReady();
    EXPECT_EQ(capture.exportCaptureStatus().state, playback::visuals::FrameTapState::Faulted);

    source.fail = false;
    source.rgba = solidRgba(4, 5, 6, 255);
    ASSERT_TRUE(capture.openExportCapture(2, 1, std::nullopt));
    auto const status = capture.exportCaptureStatus();
    EXPECT_EQ(status.state, playback::visuals::FrameTapState::Active);
    EXPECT_EQ(status.error, playback::visuals::FrameTapError::None);
    EXPECT_EQ(status.bufferedFrames, 0u);
    EXPECT_FALSE(status.armed);

    ASSERT_TRUE(capture.armExportCapture(ticket(11)));
    capture.onFrameReady();
    auto frame = capture.collectExportFrame({});
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->ticket.frameIndex, 11u);
    EXPECT_FALSE(frame->alphaKey.has_value());
    EXPECT_FALSE(frame->alphaKeyed);
    playback::visuals::framePixelBufferPool().release(std::move(frame->pixels));
}
