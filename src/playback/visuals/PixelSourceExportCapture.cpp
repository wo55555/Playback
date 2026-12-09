#include "PixelSourceExportCapture.h"

#include "playback/exporting/AlphaKey.h"

#include <cstring>
#include <limits>
#include <utility>

namespace playback::visuals {

namespace {

constexpr uint32_t MaxCapturedDimension = 16384;
constexpr uint64_t MaxCapturedBytes     = 512ull * 1024 * 1024;

[[nodiscard]] bool fitsCapture(uint32_t width, uint32_t height, uint64_t& bytes) {
    if (width == 0 || height == 0 || width > MaxCapturedDimension || height > MaxCapturedDimension) return false;
    uint64_t const rowBytes = static_cast<uint64_t>(width) * 4;
    bytes                   = rowBytes * height;
    return bytes <= MaxCapturedBytes && bytes <= std::numeric_limits<size_t>::max();
}

void copyPacked(std::vector<std::byte>& destination, std::vector<uint8_t> const& source, size_t bytes) {
    std::memcpy(destination.data(), source.data(), bytes);
}

} // namespace

PixelSourceExportCapture::PixelSourceExportCapture(ExportPixelSource readPixels, FramePixelBufferPool* pool)
: mReadPixels(std::move(readPixels)),
  mPool(pool != nullptr ? pool : &framePixelBufferPool()) {}

bool PixelSourceExportCapture::openExportCapture(
    uint32_t                capacity,
    uint32_t                downsample,
    std::optional<uint32_t> alphaKey
) {
    if (!mReadPixels || capacity == 0 || downsample == 0) return false;
    std::scoped_lock lock(mSessionMutex);
    if (mSession) {
        mFrameTap.cancel(*mSession);
        mFrameTap.close(*mSession);
        mSession.reset();
    }
    FrameTapSession session;
    if (mFrameTap.open({capacity, downsample, false, alphaKey}, session) != FrameTapOpenResult::Opened) return false;
    mSession = session;
    return true;
}

void PixelSourceExportCapture::closeExportCapture() {
    std::scoped_lock lock(mSessionMutex);
    if (!mSession) return;
    mFrameTap.cancel(*mSession);
    mFrameTap.close(*mSession);
    mSession.reset();
}

bool PixelSourceExportCapture::armExportCapture(FrameTicket const& ticket) {
    auto const current = session();
    if (!current) return false;
    return mFrameTap.tryArm(*current, ticket) == FrameTapArmResult::Armed;
}

std::optional<CapturedFrame> PixelSourceExportCapture::collectExportFrame(std::chrono::milliseconds wait) {
    auto const current = session();
    if (!current) return std::nullopt;
    if (wait > std::chrono::milliseconds::zero()) return mFrameTap.waitPop(*current, wait);
    return mFrameTap.tryPop(*current);
}

FrameTapStatus PixelSourceExportCapture::exportCaptureStatus() const {
    auto const current = session();
    if (!current) return {};
    return mFrameTap.status(*current);
}

bool PixelSourceExportCapture::canCaptureSubmittedScene() const { return static_cast<bool>(mReadPixels); }

void PixelSourceExportCapture::pollFrameCapture() {}

void PixelSourceExportCapture::onFrameReady() {
    if (!mReadPixels) return;
    if (!mFrameTap.hasArmedCapture()) return;

    auto const alphaKey   = mFrameTap.captureAlphaKey();
    auto const downsample = mFrameTap.captureDownsample();

    uint32_t             width{};
    uint32_t             height{};
    std::vector<uint8_t> rgba;
    if (!mReadPixels(width, height, rgba)) {
        mFrameTap.failActive(FrameTapError::MapFailed, "The export pixel source failed to read the framebuffer");
        return;
    }
    uint64_t bytes{};
    if (!fitsCapture(width, height, bytes) || rgba.size() < bytes) {
        mFrameTap.failActive(FrameTapError::UnsupportedFormat, "The export pixel source returned an unsupported image");
        return;
    }

    auto capture = mFrameTap.beginCapture();
    if (!capture) return;

    bool const    keyed = alphaKey.has_value() && downsample >= 2;
    CapturedFrame frame;
    frame.width       = width;
    frame.height      = height;
    frame.rowPitch    = width * 4;
    frame.pixelFormat = FramePixelFormat::Rgba8;
    frame.colorSpace  = FrameColorSpace::SdrSrgb;
    frame.alphaKeyed  = keyed;
    frame.pixels      = mPool->acquire(static_cast<size_t>(bytes));
    if (keyed) {
        exporting::keyDownsampleRows(
            rgba.data(),
            width,
            height,
            width * 4,
            false,
            *alphaKey,
            reinterpret_cast<uint8_t*>(frame.pixels.data()),
            width,
            height,
            0,
            height
        );
    } else {
        copyPacked(frame.pixels, rgba, static_cast<size_t>(bytes));
    }
    mFrameTap.complete(*capture, std::move(frame));
}

std::optional<FrameTapSession> PixelSourceExportCapture::session() const {
    std::scoped_lock lock(mSessionMutex);
    return mSession;
}

} // namespace playback::visuals
