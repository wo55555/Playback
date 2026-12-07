#pragma once

#include "playback/visuals/FrameTap.h"

#include <chrono>
#include <cstdint>
#include <optional>

namespace playback::visuals {

class IExportFrameCapture {
public:
    virtual ~IExportFrameCapture() = default;

    [[nodiscard]] virtual bool
    openExportCapture(uint32_t capacity, uint32_t downsample, std::optional<uint32_t> alphaKey = std::nullopt) = 0;
    virtual void                                       closeExportCapture()                                    = 0;
    [[nodiscard]] virtual bool                         armExportCapture(FrameTicket const& ticket)             = 0;
    [[nodiscard]] virtual std::optional<CapturedFrame> collectExportFrame(std::chrono::milliseconds wait = {}) = 0;
    [[nodiscard]] virtual FrameTapStatus               exportCaptureStatus() const                             = 0;
    [[nodiscard]] virtual bool                         canCaptureSubmittedScene() const                        = 0;
    virtual void                                       pollFrameCapture()                                      = 0;
};

[[nodiscard]] IExportFrameCapture& exportFrameCapture();

} // namespace playback::visuals
