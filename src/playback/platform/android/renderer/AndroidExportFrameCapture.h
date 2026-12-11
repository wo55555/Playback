#pragma once

#include "playback/visuals/CaptureArbitrator.h"
#include "playback/visuals/PixelSourceExportCapture.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

namespace playback::platform::android {

// Reads the default framebuffer as tightly packed top-left RGBA8. The overlay implements this with
// glReadPixels plus a vertical flip, on the GL thread and before overlay UI is drawn.
using AndroidFramebufferRead = std::function<bool(uint32_t& width, uint32_t& height, std::vector<uint8_t>& rgba)>;

// Thin GL binding over PixelSourceExportCapture. The swap hook calls onFrameReady before drawing UI;
// it is injected into the export coordinator as IExportFrameCapture for the export thread.
class AndroidExportFrameCapture final : public visuals::IExportFrameCapture {
public:
    explicit AndroidExportFrameCapture(AndroidFramebufferRead readFramebuffer);
    ~AndroidExportFrameCapture() override;

    void setCaptureArbitrator(visuals::CaptureArbitrator* arbitrator) noexcept;

    [[nodiscard]] bool
    openExportCapture(uint32_t capacity, uint32_t downsample, std::optional<uint32_t> alphaKey = std::nullopt) override;
    void               closeExportCapture() override;
    [[nodiscard]] bool armExportCapture(visuals::FrameTicket const& ticket) override;
    [[nodiscard]] std::optional<visuals::CapturedFrame>
                                          collectExportFrame(std::chrono::milliseconds wait = {}) override;
    [[nodiscard]] visuals::FrameTapStatus exportCaptureStatus() const override;
    [[nodiscard]] bool                    canCaptureSubmittedScene() const override;
    void                                  pollFrameCapture() override;

    void onFrameReady();

private:
    visuals::PixelSourceExportCapture        mCapture;
    std::atomic<visuals::CaptureArbitrator*> mArbitrator{nullptr};
};

} // namespace playback::platform::android
