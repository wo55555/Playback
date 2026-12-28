#include "PixelSourceExportCapture.h"

#include "playback/core/replay/PreviewFramePolicy.h"
#include "playback/exporting/AlphaKey.h"

#include <cstring>
#include <limits>
#include <utility>

namespace playback::visuals {

namespace {

constexpr uint64_t MaxCapturedBytes = 512ull * 1024 * 1024;

[[nodiscard]] bool fitsCapture(uint32_t width, uint32_t height, uint64_t& bytes) {
    if (width == 0 || height == 0 || width > core::replay::kMaxRenderFrameDimension
        || height > core::replay::kMaxRenderFrameDimension)
        return false;
    uint64_t const rowBytes = static_cast<uint64_t>(width) * 4;
    bytes                   = rowBytes * height;
    return bytes <= MaxCapturedBytes && bytes <= std::numeric_limits<size_t>::max();
}

void copyPacked(std::vector<std::byte>& destination, std::vector<uint8_t> const& source, size_t bytes) {
    std::memcpy(destination.data(), source.data(), bytes);
}

void boxDownsampleRgba(
    uint8_t const* source,
    uint32_t       srcWidth,
    uint32_t       downsample,
    uint8_t*       destination,
    uint32_t       outWidth,
    uint32_t       outHeight
) noexcept {
    uint64_t const blockPixels = static_cast<uint64_t>(downsample) * downsample;
    uint64_t const half        = blockPixels / 2u;
    size_t const   srcRowPitch = static_cast<size_t>(srcWidth) * 4;

    for (uint32_t y = 0; y < outHeight; ++y) {
        auto* out = destination + static_cast<size_t>(y) * outWidth * 4;
        for (uint32_t x = 0; x < outWidth; ++x, out += 4) {
            uint64_t sumR = 0;
            uint64_t sumG = 0;
            uint64_t sumB = 0;
            uint64_t sumA = 0;
            for (uint32_t dy = 0; dy < downsample; ++dy) {
                auto const* row = source + (static_cast<size_t>(y) * downsample + dy) * srcRowPitch
                                + static_cast<size_t>(x) * downsample * 4;
                for (uint32_t dx = 0; dx < downsample; ++dx, row += 4) {
                    sumR += row[0];
                    sumG += row[1];
                    sumB += row[2];
                    sumA += row[3];
                }
            }
            out[0] = static_cast<uint8_t>((sumR + half) / blockPixels);
            out[1] = static_cast<uint8_t>((sumG + half) / blockPixels);
            out[2] = static_cast<uint8_t>((sumB + half) / blockPixels);
            out[3] = static_cast<uint8_t>((sumA + half) / blockPixels);
        }
    }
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
    auto capture = mFrameTap.beginCapture();
    if (!capture) return;

    uint32_t             width{};
    uint32_t             height{};
    std::vector<uint8_t> rgba;
    if (!mReadPixels(width, height, rgba)) {
        mFrameTap.fail(*capture, FrameTapError::MapFailed, "The export pixel source failed to read the framebuffer");
        return;
    }
    uint64_t bytes{};
    if (!fitsCapture(width, height, bytes) || rgba.size() < bytes) {
        mFrameTap
            .fail(*capture, FrameTapError::UnsupportedFormat, "The export pixel source returned an unsupported image");
        return;
    }

    auto const alphaKey      = capture->config.alphaKey;
    auto const downsample    = capture->config.downsample;
    bool const canDownsample = downsample >= 2 && width >= downsample && height >= downsample
                            && (width % downsample) == 0 && (height % downsample) == 0;
    uint32_t const outWidth    = canDownsample ? (width / downsample) : width;
    uint32_t const outHeight   = canDownsample ? (height / downsample) : height;
    uint32_t const outRowPitch = outWidth * 4;
    uint64_t const outBytes    = static_cast<uint64_t>(outRowPitch) * outHeight;

    CapturedFrame frame;
    frame.width       = outWidth;
    frame.height      = outHeight;
    frame.rowPitch    = outRowPitch;
    frame.pixelFormat = FramePixelFormat::Rgba8;
    frame.colorSpace  = FrameColorSpace::SdrSrgb;
    frame.pixels      = mPool->acquire(static_cast<size_t>(outBytes));
    if (canDownsample && alphaKey.has_value()) {
        exporting::keyDownsampleRows(
            rgba.data(),
            width,
            height,
            width * 4,
            false,
            *alphaKey,
            reinterpret_cast<uint8_t*>(frame.pixels.data()),
            outWidth,
            outHeight,
            0,
            outHeight
        );
        frame.alphaKeyed = true;
    } else if (canDownsample) {
        boxDownsampleRgba(
            rgba.data(),
            width,
            downsample,
            reinterpret_cast<uint8_t*>(frame.pixels.data()),
            outWidth,
            outHeight
        );
        frame.alphaKeyed = false;
    } else {
        copyPacked(frame.pixels, rgba, static_cast<size_t>(bytes));
        frame.alphaKeyed = false;
    }
    mFrameTap.complete(*capture, std::move(frame));
}

std::optional<FrameTapSession> PixelSourceExportCapture::session() const {
    std::scoped_lock lock(mSessionMutex);
    return mSession;
}

} // namespace playback::visuals
