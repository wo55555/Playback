#include "playback/platform/android/renderer/AndroidExportFrameCapture.h"

#include <utility>

namespace playback::platform::android {

AndroidExportFrameCapture::AndroidExportFrameCapture(AndroidFramebufferRead readFramebuffer)
: mCapture(std::move(readFramebuffer)) {}

bool AndroidExportFrameCapture::openExportCapture(
    uint32_t                capacity,
    uint32_t                downsample,
    std::optional<uint32_t> alphaKey
) {
    return mCapture.openExportCapture(capacity, downsample, alphaKey);
}

void AndroidExportFrameCapture::closeExportCapture() { mCapture.closeExportCapture(); }

bool AndroidExportFrameCapture::armExportCapture(visuals::FrameTicket const& ticket) {
    return mCapture.armExportCapture(ticket);
}

std::optional<visuals::CapturedFrame> AndroidExportFrameCapture::collectExportFrame(std::chrono::milliseconds wait) {
    return mCapture.collectExportFrame(wait);
}

visuals::FrameTapStatus AndroidExportFrameCapture::exportCaptureStatus() const {
    return mCapture.exportCaptureStatus();
}

bool AndroidExportFrameCapture::canCaptureSubmittedScene() const { return mCapture.canCaptureSubmittedScene(); }

void AndroidExportFrameCapture::pollFrameCapture() { mCapture.pollFrameCapture(); }

void AndroidExportFrameCapture::onFrameReady() { mCapture.onFrameReady(); }

} // namespace playback::platform::android
