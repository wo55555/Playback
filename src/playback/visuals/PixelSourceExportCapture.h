#pragma once

#include "playback/visuals/ExportFrameCapture.h"
#include "playback/visuals/FramePixelBufferPool.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

namespace playback::visuals {

// Reads one tightly packed top-left RGBA8 image of the current framebuffer. Called on the producer thread
// (the GL thread for Android) only while a ticket is armed and capacity allows. False, or a zero/oversized
// image, faults the session instead of delivering a frame.
using ExportPixelSource = std::function<bool(uint32_t& width, uint32_t& height, std::vector<uint8_t>& rgba)>;

// Portable IExportFrameCapture over FrameTap. The producer calls onFrameReady once per presented frame, before
// overlay UI is drawn; open/arm/collect/status/close run on the export thread. FrameTap is the only cross-thread
// synchronization, so a read that finishes after close is dropped rather than delivered.
class PixelSourceExportCapture final : public IExportFrameCapture {
public:
    explicit PixelSourceExportCapture(ExportPixelSource readPixels, FramePixelBufferPool* pool = nullptr);

    [[nodiscard]] bool
    openExportCapture(uint32_t capacity, uint32_t downsample, std::optional<uint32_t> alphaKey = std::nullopt) override;
    void                                       closeExportCapture() override;
    [[nodiscard]] bool                         armExportCapture(FrameTicket const& ticket) override;
    [[nodiscard]] std::optional<CapturedFrame> collectExportFrame(std::chrono::milliseconds wait = {}) override;
    [[nodiscard]] FrameTapStatus               exportCaptureStatus() const override;
    // The producer reads the framebuffer synchronously, so a submitted scene is captured on the next onFrameReady.
    [[nodiscard]] bool canCaptureSubmittedScene() const override;
    void               pollFrameCapture() override;

    // Producer thread, before overlay UI. Reads and completes the armed ticket, or does nothing when idle.
    void onFrameReady();

private:
    [[nodiscard]] std::optional<FrameTapSession> session() const;

    ExportPixelSource              mReadPixels;
    FramePixelBufferPool*          mPool;
    FrameTap                       mFrameTap;
    mutable std::mutex             mSessionMutex;
    std::optional<FrameTapSession> mSession;
};

} // namespace playback::visuals
