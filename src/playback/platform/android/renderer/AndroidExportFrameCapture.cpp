#include "playback/platform/android/renderer/AndroidExportFrameCapture.h"

#include <utility>

namespace playback::platform::android {

AndroidExportFrameCapture::AndroidExportFrameCapture(AndroidFramebufferRead readFramebuffer)
: mCapture(std::move(readFramebuffer)) {}

AndroidExportFrameCapture::~AndroidExportFrameCapture() {
    if (auto* arb = mArbitrator.exchange(nullptr, std::memory_order_acq_rel)) {
        arb->setExportActive(false);
    }
}

void AndroidExportFrameCapture::setCaptureArbitrator(visuals::CaptureArbitrator* arbitrator) noexcept {
    auto* old = mArbitrator.exchange(arbitrator, std::memory_order_acq_rel);
    if (old && old != arbitrator) {
        old->setExportActive(false);
    }
    if (arbitrator) {
        arbitrator->setExportActive(mCapture.exportCaptureStatus().state == visuals::FrameTapState::Active);
    }
}

bool AndroidExportFrameCapture::openExportCapture(
    uint32_t                capacity,
    uint32_t                downsample,
    std::optional<uint32_t> alphaKey
) {
    bool const opened = mCapture.openExportCapture(capacity, downsample, alphaKey);
    if (auto* arb = mArbitrator.load(std::memory_order_acquire)) {
        arb->setExportActive(opened);
    }
    return opened;
}

void AndroidExportFrameCapture::closeExportCapture() {
    mCapture.closeExportCapture();
    if (auto* arb = mArbitrator.load(std::memory_order_acquire)) {
        arb->setExportActive(false);
    }
}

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
