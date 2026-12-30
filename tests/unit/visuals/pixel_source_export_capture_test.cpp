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

void verifyReopenDuringReadback(bool failOldRead) {
    FakePixels source;
    source.fail = failOldRead;
    playback::visuals::PixelSourceExportCapture capture(
        [&source, &capture](uint32_t& width, uint32_t& height, std::vector<uint8_t>& rgba) {
            if (source.reads == 0) {
                auto const claimed = capture.exportCaptureStatus();
                EXPECT_FALSE(claimed.armed);
                EXPECT_EQ(claimed.inFlightFrames, 1u);
                capture.closeExportCapture();
                EXPECT_TRUE(capture.openExportCapture(1, 1, std::nullopt));
                EXPECT_TRUE(capture.armExportCapture(ticket(2)));
            }
            return source.read(width, height, rgba);
        }
    );
    ASSERT_TRUE(capture.openExportCapture(1, 1, std::nullopt));
    ASSERT_TRUE(capture.armExportCapture(ticket(1)));
    capture.onFrameReady();

    ASSERT_EQ(source.reads, 1);
    auto const status = capture.exportCaptureStatus();
    EXPECT_EQ(status.state, playback::visuals::FrameTapState::Active);
    EXPECT_EQ(status.error, playback::visuals::FrameTapError::None);
    EXPECT_TRUE(status.armed);
    EXPECT_EQ(status.inFlightFrames, 0u);
    EXPECT_EQ(status.bufferedFrames, 0u);
    EXPECT_FALSE(capture.collectExportFrame({}).has_value());

    source.fail = false;
    source.rgba = solidRgba(42, 0, 0, 255);
    capture.onFrameReady();
    EXPECT_EQ(source.reads, 2);
    auto frame = capture.collectExportFrame({});
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->ticket.frameIndex, 2u);
    ASSERT_EQ(frame->pixels.size(), source.rgba.size());
    EXPECT_EQ(static_cast<uint8_t>(frame->pixels[0]), 42);
    playback::visuals::framePixelBufferPool().release(std::move(frame->pixels));
    EXPECT_TRUE(capture.armExportCapture(ticket(3)));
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

TEST(PixelSourceExportCaptureTest, SuccessfulReadbackDoesNotDeliverToReopenedSession) {
    verifyReopenDuringReadback(false);
}

TEST(PixelSourceExportCaptureTest, FailedReadbackDoesNotFaultReopenedSession) { verifyReopenDuringReadback(true); }

TEST(PixelSourceExportCaptureTest, AlphaKeyFlagCarriedToFrame) {
    FakePixels source;
    source.rgba  = solidRgba(10, 20, 30, 255);
    auto capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 2, 0x0A141Eu));
    ASSERT_TRUE(capture.armExportCapture(ticket(6)));

    capture.onFrameReady();

    auto frame = capture.collectExportFrame({});
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->width, 1u);
    EXPECT_EQ(frame->height, 1u);
    EXPECT_EQ(frame->rowPitch, 4u);
    EXPECT_TRUE(frame->alphaKey.has_value());
    EXPECT_EQ(*frame->alphaKey, 0x0A141Eu);
    EXPECT_TRUE(frame->alphaKeyed);
    ASSERT_EQ(frame->pixels.size(), 4u);
    EXPECT_EQ(static_cast<uint8_t>(frame->pixels[3]), 0);
    playback::visuals::framePixelBufferPool().release(std::move(frame->pixels));
}

TEST(PixelSourceExportCaptureTest, NonAlphaKey2xSsaaBoxAverages) {
    auto const setPixel =
        [](std::vector<uint8_t>& buf, uint32_t w, uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            size_t const offset = (static_cast<size_t>(y) * w + x) * 4;
            buf[offset]         = r;
            buf[offset + 1]     = g;
            buf[offset + 2]     = b;
            buf[offset + 3]     = a;
        };

    FakePixels source;
    source.width  = 4;
    source.height = 4;
    source.rgba.assign(4 * 4 * 4, 0);

    // Block (0,0): exact average (10, 20, 30, 255)
    setPixel(source.rgba, 4, 0, 0, 0, 10, 20, 255);
    setPixel(source.rgba, 4, 1, 0, 20, 30, 40, 255);
    setPixel(source.rgba, 4, 0, 1, 0, 10, 20, 255);
    setPixel(source.rgba, 4, 1, 1, 20, 30, 40, 255);
    // Block (1,0): rounding check (1+2+0+0+2)/4 = 1, (2+2+3+3+2)/4 = 3
    setPixel(source.rgba, 4, 2, 0, 1, 2, 200, 100);
    setPixel(source.rgba, 4, 3, 0, 2, 2, 201, 101);
    setPixel(source.rgba, 4, 2, 1, 0, 3, 201, 101);
    setPixel(source.rgba, 4, 3, 1, 0, 3, 200, 100);
    // Block (0,1): solid (100, 150, 200, 128)
    setPixel(source.rgba, 4, 0, 2, 100, 150, 200, 128);
    setPixel(source.rgba, 4, 1, 2, 100, 150, 200, 128);
    setPixel(source.rgba, 4, 0, 3, 100, 150, 200, 128);
    setPixel(source.rgba, 4, 1, 3, 100, 150, 200, 128);
    // Block (1,1): (0+0+0+255+2)/4 = 64
    setPixel(source.rgba, 4, 2, 2, 0, 0, 0, 0);
    setPixel(source.rgba, 4, 3, 2, 0, 0, 0, 0);
    setPixel(source.rgba, 4, 2, 3, 0, 0, 0, 0);
    setPixel(source.rgba, 4, 3, 3, 255, 255, 255, 255);

    auto capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 2, std::nullopt));
    ASSERT_TRUE(capture.armExportCapture(ticket(20)));
    capture.onFrameReady();

    auto frame = capture.collectExportFrame({});
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->width, 2u);
    EXPECT_EQ(frame->height, 2u);
    EXPECT_EQ(frame->rowPitch, 8u);
    EXPECT_FALSE(frame->alphaKeyed);
    ASSERT_EQ(frame->pixels.size(), 16u);

    auto const px = [&](size_t idx, size_t ch) { return static_cast<uint8_t>(frame->pixels[idx * 4 + ch]); };
    EXPECT_EQ(px(0, 0), 10);
    EXPECT_EQ(px(0, 1), 20);
    EXPECT_EQ(px(0, 2), 30);
    EXPECT_EQ(px(0, 3), 255);

    EXPECT_EQ(px(1, 0), 1);
    EXPECT_EQ(px(1, 1), 3);
    EXPECT_EQ(px(1, 2), 201);
    EXPECT_EQ(px(1, 3), 101);

    EXPECT_EQ(px(2, 0), 100);
    EXPECT_EQ(px(2, 1), 150);
    EXPECT_EQ(px(2, 2), 200);
    EXPECT_EQ(px(2, 3), 128);

    EXPECT_EQ(px(3, 0), 64);
    EXPECT_EQ(px(3, 1), 64);
    EXPECT_EQ(px(3, 2), 64);
    EXPECT_EQ(px(3, 3), 64);
    playback::visuals::framePixelBufferPool().release(std::move(frame->pixels));
}

TEST(PixelSourceExportCaptureTest, NonAlphaKey4xSsaaBoxAverages) {
    FakePixels source;
    source.width  = 8;
    source.height = 4;
    source.rgba.assign(8 * 4 * 4, 0);

    for (uint32_t y = 0; y < 4; ++y) {
        for (uint32_t x = 0; x < 4; ++x) {
            size_t const leftOffset     = (static_cast<size_t>(y) * 8 + x) * 4;
            source.rgba[leftOffset]     = static_cast<uint8_t>((x + y) * 10);
            source.rgba[leftOffset + 1] = 80;
            source.rgba[leftOffset + 2] = 120;
            source.rgba[leftOffset + 3] = 255;

            size_t const rightOffset     = (static_cast<size_t>(y) * 8 + x + 4) * 4;
            source.rgba[rightOffset]     = 200;
            source.rgba[rightOffset + 1] = 100;
            source.rgba[rightOffset + 2] = 50;
            source.rgba[rightOffset + 3] = static_cast<uint8_t>((x * 4 + y) % 2 == 0 ? 100 : 101);
        }
    }

    auto capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 4, std::nullopt));
    ASSERT_TRUE(capture.armExportCapture(ticket(21)));
    capture.onFrameReady();

    auto frame = capture.collectExportFrame({});
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->width, 2u);
    EXPECT_EQ(frame->height, 1u);
    EXPECT_EQ(frame->rowPitch, 8u);
    EXPECT_FALSE(frame->alphaKeyed);
    ASSERT_EQ(frame->pixels.size(), 8u);

    auto const px = [&](size_t idx, size_t ch) { return static_cast<uint8_t>(frame->pixels[idx * 4 + ch]); };
    // Average of (x+y)*10 for x,y in 0..3 is 30
    EXPECT_EQ(px(0, 0), 30);
    EXPECT_EQ(px(0, 1), 80);
    EXPECT_EQ(px(0, 2), 120);
    EXPECT_EQ(px(0, 3), 255);

    // Average of eight 100s and eight 101s: (1608 + 8) / 16 = 101
    EXPECT_EQ(px(1, 0), 200);
    EXPECT_EQ(px(1, 1), 100);
    EXPECT_EQ(px(1, 2), 50);
    EXPECT_EQ(px(1, 3), 101);
    playback::visuals::framePixelBufferPool().release(std::move(frame->pixels));
}

TEST(PixelSourceExportCaptureTest, AlphaKey2xSsaaKeysAndBlends) {
    auto const setPixel =
        [](std::vector<uint8_t>& buf, uint32_t w, uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            size_t const offset = (static_cast<size_t>(y) * w + x) * 4;
            buf[offset]         = r;
            buf[offset + 1]     = g;
            buf[offset + 2]     = b;
            buf[offset + 3]     = a;
        };

    constexpr uint32_t kKey = 0xFF00FFu;
    FakePixels         source;
    source.width  = 4;
    source.height = 4;
    source.rgba.assign(4 * 4 * 4, 0);

    // Block (0,0): all key -> transparent (0,0,0,0)
    for (uint32_t y = 0; y < 2; ++y) {
        for (uint32_t x = 0; x < 2; ++x) setPixel(source.rgba, 4, x, y, 255, 0, 255, 255);
    }
    // Block (1,0): half key, half opaque -> straight alpha blend (40, 80, 120, 128)
    setPixel(source.rgba, 4, 2, 0, 255, 0, 255, 255);
    setPixel(source.rgba, 4, 3, 0, 20, 60, 100, 255);
    setPixel(source.rgba, 4, 2, 1, 60, 100, 140, 255);
    setPixel(source.rgba, 4, 3, 1, 255, 0, 255, 255);
    // Block (0,1): half key, half opaque -> (10, 20, 30, 128)
    setPixel(source.rgba, 4, 0, 2, 10, 20, 30, 255);
    setPixel(source.rgba, 4, 1, 2, 255, 0, 255, 255);
    setPixel(source.rgba, 4, 0, 3, 255, 0, 255, 255);
    setPixel(source.rgba, 4, 1, 3, 10, 20, 30, 255);
    // Block (1,1): all opaque -> (50, 60, 70, 255)
    for (uint32_t y = 2; y < 4; ++y) {
        for (uint32_t x = 2; x < 4; ++x) setPixel(source.rgba, 4, x, y, 50, 60, 70, 255);
    }

    auto capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 2, kKey));
    ASSERT_TRUE(capture.armExportCapture(ticket(22)));
    capture.onFrameReady();

    auto frame = capture.collectExportFrame({});
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->width, 2u);
    EXPECT_EQ(frame->height, 2u);
    EXPECT_EQ(frame->rowPitch, 8u);
    EXPECT_TRUE(frame->alphaKeyed);
    ASSERT_EQ(frame->pixels.size(), 16u);

    auto const px = [&](size_t idx, size_t ch) { return static_cast<uint8_t>(frame->pixels[idx * 4 + ch]); };
    EXPECT_EQ(px(0, 0), 0);
    EXPECT_EQ(px(0, 1), 0);
    EXPECT_EQ(px(0, 2), 0);
    EXPECT_EQ(px(0, 3), 0);

    EXPECT_EQ(px(1, 0), 40);
    EXPECT_EQ(px(1, 1), 80);
    EXPECT_EQ(px(1, 2), 120);
    EXPECT_EQ(px(1, 3), 128);

    EXPECT_EQ(px(2, 0), 10);
    EXPECT_EQ(px(2, 1), 20);
    EXPECT_EQ(px(2, 2), 30);
    EXPECT_EQ(px(2, 3), 128);

    EXPECT_EQ(px(3, 0), 50);
    EXPECT_EQ(px(3, 1), 60);
    EXPECT_EQ(px(3, 2), 70);
    EXPECT_EQ(px(3, 3), 255);
    playback::visuals::framePixelBufferPool().release(std::move(frame->pixels));
}

TEST(PixelSourceExportCaptureTest, NonDivisibleDimensionsPassThrough) {
    FakePixels source;
    source.width  = 5;
    source.height = 5;
    source.rgba.resize(5 * 5 * 4);
    for (size_t i = 0; i < 25; ++i) {
        source.rgba[i * 4]     = static_cast<uint8_t>(i);
        source.rgba[i * 4 + 1] = static_cast<uint8_t>(i + 1);
        source.rgba[i * 4 + 2] = static_cast<uint8_t>(i + 2);
        source.rgba[i * 4 + 3] = 255;
    }

    auto capture = captureOf(source);
    ASSERT_TRUE(capture.openExportCapture(2, 2, 0x0A141Eu));
    ASSERT_TRUE(capture.armExportCapture(ticket(23)));
    capture.onFrameReady();

    auto frame = capture.collectExportFrame({});
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->width, 5u);
    EXPECT_EQ(frame->height, 5u);
    EXPECT_EQ(frame->rowPitch, 20u);
    EXPECT_FALSE(frame->alphaKeyed);
    ASSERT_EQ(frame->pixels.size(), source.rgba.size());
    EXPECT_EQ(static_cast<uint8_t>(frame->pixels[0]), 0);
    EXPECT_EQ(static_cast<uint8_t>(frame->pixels[1]), 1);
    EXPECT_EQ(static_cast<uint8_t>(frame->pixels[2]), 2);
    EXPECT_EQ(static_cast<uint8_t>(frame->pixels[3]), 255);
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
