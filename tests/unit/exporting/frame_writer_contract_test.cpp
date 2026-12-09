#include "playback/exporting/FrameWriterUtils.h"
#include "playback/visuals/FrameCaptureTypes.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

visuals::CapturedFrame makeFrame(uint32_t width, uint32_t height, uint32_t rowPitch, visuals::FramePixelFormat format) {
    visuals::CapturedFrame frame;
    frame.ticket.frameIndex     = 0;
    frame.ticket.ptsDenominator = 1;
    frame.width                 = width;
    frame.height                = height;
    frame.rowPitch              = rowPitch;
    frame.pixelFormat           = format;
    frame.colorSpace            = visuals::FrameColorSpace::SdrSrgb;
    frame.pixels.assign(static_cast<size_t>(rowPitch) * height, std::byte{0});
    return frame;
}

void putPixel(visuals::CapturedFrame& frame, uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    auto* pixel = reinterpret_cast<uint8_t*>(frame.pixels.data()) + static_cast<size_t>(y) * frame.rowPitch
                + static_cast<size_t>(x) * 4;
    if (frame.pixelFormat == visuals::FramePixelFormat::Bgra8) {
        pixel[0] = b;
        pixel[1] = g;
        pixel[2] = r;
        pixel[3] = a;
        return;
    }
    pixel[0] = r;
    pixel[1] = g;
    pixel[2] = b;
    pixel[3] = a;
}

void fillSolid(visuals::CapturedFrame& frame, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    for (uint32_t y = 0; y < frame.height; ++y) {
        for (uint32_t x = 0; x < frame.width; ++x) {
            putPixel(frame, x, y, r, g, b, a);
        }
    }
}

uint8_t const* pixelAt(std::vector<uint8_t> const& rgba, uint32_t width, uint32_t x, uint32_t y) {
    return rgba.data() + (static_cast<size_t>(y) * width + x) * 4;
}

TEST(FrameWriterContractTest, ValidateFrameRejectsBadStrideAndSize) {
    auto valid = makeFrame(2, 2, 8, visuals::FramePixelFormat::Rgba8);
    EXPECT_TRUE(detail::validateFrame(valid));

    auto shortStride = makeFrame(2, 2, 4, visuals::FramePixelFormat::Rgba8);
    EXPECT_FALSE(detail::validateFrame(shortStride));

    auto truncated = makeFrame(2, 2, 8, visuals::FramePixelFormat::Rgba8);
    truncated.pixels.resize(8);
    EXPECT_FALSE(detail::validateFrame(truncated));

    auto empty = makeFrame(0, 2, 0, visuals::FramePixelFormat::Rgba8);
    EXPECT_FALSE(detail::validateFrame(empty));

    auto oversized = makeFrame(
        detail::MaxFrameDimension + 1,
        1,
        (detail::MaxFrameDimension + 1) * 4,
        visuals::FramePixelFormat::Rgba8
    );
    EXPECT_FALSE(detail::validateFrame(oversized));

    auto badPts                  = makeFrame(2, 2, 8, visuals::FramePixelFormat::Rgba8);
    badPts.ticket.ptsDenominator = 0;
    EXPECT_FALSE(detail::validateFrame(badPts));
}

TEST(FrameWriterContractTest, NormalizeFrameConvertsBgraToRgba) {
    auto frame = makeFrame(2, 1, 8, visuals::FramePixelFormat::Bgra8);
    putPixel(frame, 0, 0, 10, 20, 30, 40);
    putPixel(frame, 1, 0, 50, 60, 70, 80);

    ASSERT_TRUE(detail::normalizeFrame(frame, 2, 1));
    EXPECT_EQ(frame.pixelFormat, visuals::FramePixelFormat::Rgba8);
    EXPECT_EQ(frame.width, 2u);
    EXPECT_EQ(frame.height, 1u);
    EXPECT_EQ(frame.rowPitch, 8u);

    std::vector<uint8_t> packed;
    detail::copyPackedRgba(frame, packed);
    ASSERT_EQ(packed.size(), 8u);
    EXPECT_EQ(pixelAt(packed, 2, 0, 0)[0], 10);
    EXPECT_EQ(pixelAt(packed, 2, 0, 0)[1], 20);
    EXPECT_EQ(pixelAt(packed, 2, 0, 0)[2], 30);
    EXPECT_EQ(pixelAt(packed, 2, 0, 0)[3], 40);
    EXPECT_EQ(pixelAt(packed, 2, 1, 0)[0], 50);
    EXPECT_EQ(pixelAt(packed, 2, 1, 0)[1], 60);
    EXPECT_EQ(pixelAt(packed, 2, 1, 0)[2], 70);
    EXPECT_EQ(pixelAt(packed, 2, 1, 0)[3], 80);
}

TEST(FrameWriterContractTest, NormalizeFrameDownscalesToTarget) {
    auto integer = makeFrame(4, 2, 16, visuals::FramePixelFormat::Rgba8);
    fillSolid(integer, 0, 0, 0, 0);
    putPixel(integer, 0, 0, 10, 0, 0, 255);
    putPixel(integer, 1, 0, 30, 0, 0, 255);
    putPixel(integer, 0, 1, 50, 0, 0, 255);
    putPixel(integer, 1, 1, 70, 0, 0, 255);
    putPixel(integer, 2, 0, 4, 8, 12, 16);
    putPixel(integer, 3, 0, 4, 8, 12, 16);
    putPixel(integer, 2, 1, 4, 8, 12, 16);
    putPixel(integer, 3, 1, 4, 8, 12, 16);

    ASSERT_TRUE(detail::normalizeFrame(integer, 2, 1));
    EXPECT_EQ(integer.width, 2u);
    EXPECT_EQ(integer.height, 1u);
    EXPECT_EQ(integer.pixelFormat, visuals::FramePixelFormat::Rgba8);

    std::vector<uint8_t> packed;
    detail::copyPackedRgba(integer, packed);
    // (10+30+50+70+2)/4 == 40, and the right block is a uniform 4/8/12/16.
    EXPECT_EQ(pixelAt(packed, 2, 0, 0)[0], 40);
    EXPECT_EQ(pixelAt(packed, 2, 0, 0)[3], 255);
    EXPECT_EQ(pixelAt(packed, 2, 1, 0)[0], 4);
    EXPECT_EQ(pixelAt(packed, 2, 1, 0)[1], 8);
    EXPECT_EQ(pixelAt(packed, 2, 1, 0)[2], 12);
    EXPECT_EQ(pixelAt(packed, 2, 1, 0)[3], 16);

    auto boxed = makeFrame(3, 2, 12, visuals::FramePixelFormat::Rgba8);
    fillSolid(boxed, 0, 0, 0, 0);
    putPixel(boxed, 0, 0, 9, 18, 27, 36);
    putPixel(boxed, 2, 1, 100, 150, 200, 250);
    ASSERT_TRUE(detail::normalizeFrame(boxed, 2, 2));
    EXPECT_EQ(boxed.width, 2u);
    EXPECT_EQ(boxed.height, 2u);

    detail::copyPackedRgba(boxed, packed);
    // Top-left covers one source sample; bottom-right covers source columns 1..2 of the last row.
    EXPECT_EQ(pixelAt(packed, 2, 0, 0)[0], 9);
    EXPECT_EQ(pixelAt(packed, 2, 0, 0)[1], 18);
    EXPECT_EQ(pixelAt(packed, 2, 0, 0)[2], 27);
    EXPECT_EQ(pixelAt(packed, 2, 0, 0)[3], 36);
    EXPECT_EQ(pixelAt(packed, 2, 1, 1)[0], 50);
    EXPECT_EQ(pixelAt(packed, 2, 1, 1)[1], 75);
    EXPECT_EQ(pixelAt(packed, 2, 1, 1)[2], 100);
    EXPECT_EQ(pixelAt(packed, 2, 1, 1)[3], 125);
}

TEST(FrameWriterContractTest, NormalizeFrameAppliesAlphaKey) {
    auto frame = makeFrame(2, 2, 8, visuals::FramePixelFormat::Rgba8);
    fillSolid(frame, 255, 0, 0, 255);
    putPixel(frame, 0, 0, 0, 0, 255, 255);
    frame.alphaKey = 0x0000FFu;

    ASSERT_TRUE(detail::normalizeFrame(frame, 1, 1));
    EXPECT_TRUE(frame.alphaKeyed);
    EXPECT_EQ(frame.pixelFormat, visuals::FramePixelFormat::Rgba8);
    EXPECT_EQ(frame.width, 1u);
    EXPECT_EQ(frame.height, 1u);

    std::vector<uint8_t> packed;
    detail::copyPackedRgba(frame, packed);
    ASSERT_EQ(packed.size(), 4u);
    EXPECT_EQ(packed[0], 255);
    EXPECT_EQ(packed[1], 0);
    EXPECT_EQ(packed[2], 0);
    EXPECT_EQ(packed[3], 191);
}

TEST(FrameWriterContractTest, CopyPackedRgbaRemovesRowPadding) {
    auto frame = makeFrame(2, 2, 16, visuals::FramePixelFormat::Rgba8);
    putPixel(frame, 0, 0, 1, 2, 3, 4);
    putPixel(frame, 1, 0, 5, 6, 7, 8);
    putPixel(frame, 0, 1, 9, 10, 11, 12);
    putPixel(frame, 1, 1, 13, 14, 15, 16);
    auto* padding = reinterpret_cast<uint8_t*>(frame.pixels.data()) + 8;
    std::memset(padding, 0xAB, 8);

    std::vector<uint8_t> packed;
    detail::copyPackedRgba(frame, packed);
    ASSERT_EQ(packed.size(), 16u);
    uint8_t const expected[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    EXPECT_EQ(std::memcmp(packed.data(), expected, sizeof(expected)), 0);
}

TEST(FrameWriterContractTest, NativeTargetPassesFrameThroughAndUpscaleFails) {
    auto native = makeFrame(8, 4, 32, visuals::FramePixelFormat::Rgba8);
    putPixel(native, 0, 0, 11, 22, 33, 44);
    auto const* const pixelsBefore = native.pixels.data();

    ASSERT_TRUE(detail::normalizeFrame(native, 0, 0));
    EXPECT_EQ(native.width, 8u);
    EXPECT_EQ(native.height, 4u);
    EXPECT_EQ(native.rowPitch, 32u);
    EXPECT_EQ(native.pixelFormat, visuals::FramePixelFormat::Rgba8);
    EXPECT_EQ(native.pixels.data(), pixelsBefore);
    EXPECT_EQ(reinterpret_cast<uint8_t const*>(native.pixels.data())[0], 11);

    auto upscale = makeFrame(8, 4, 32, visuals::FramePixelFormat::Rgba8);
    EXPECT_FALSE(detail::normalizeFrame(upscale, 16, 8));
    EXPECT_EQ(upscale.width, 8u);
    EXPECT_EQ(upscale.height, 4u);
}

} // namespace
} // namespace playback::exporting
