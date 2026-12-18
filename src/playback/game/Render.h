#pragma once

#include "playback/game/System.h"

namespace playback::game {

struct SurfaceMetrics {
    std::uint32_t width{0};
    std::uint32_t height{0};
    float         dpiScale{1.0f};
};

struct FrameCaptureRequest {
    std::uint32_t targetWidth{0};
    std::uint32_t targetHeight{0};
    std::uint64_t frameIndex{0};
    bool          forExport{false};
};

// Successful receipts own tightly packed rows from top to bottom. Failed receipts carry no pixels.
struct FrameCaptureReceipt {
    Ticket                    ticket{};
    std::uint64_t             frameIndex{0};
    std::uint32_t             width{0};
    std::uint32_t             height{0};
    std::vector<std::uint8_t> rgbaBytes;
    Error                     error{};
};

// Render-thread callbacks borrow metrics for one draw and must never advance simulation.
class IOverlayRenderer {
public:
    virtual ~IOverlayRenderer()                         = default;
    virtual void onRenderOverlay(const SurfaceMetrics&) = 0;
};

namespace render {

// Render thread only except capture availability, submission and pending counts, which are thread-safe.
// Registration borrows the renderer until successful unregister outside its draw callback.
[[nodiscard]] Result<SurfaceMetrics> surfaceMetrics(Context&);
[[nodiscard]] Status                 registerOverlayRenderer(Context&, IOverlayRenderer& renderer);
[[nodiscard]] Status                 unregisterOverlayRenderer(Context&, IOverlayRenderer& renderer);

[[nodiscard]] bool canCaptureFrame(Context&, bool forExport = false);

// Each accepted capture delivers one render-thread receipt, including on eviction or shutdown.
// Drain before releasing resources and keep callback targets alive until the pending count is zero.
[[nodiscard]] Result<Ticket>
requestFrameCapture(Context&, FrameCaptureRequest request, std::function<void(FrameCaptureReceipt)> completion);
[[nodiscard]] std::size_t pendingCaptureCount(Context&);
[[nodiscard]] Status      drainCaptures(Context&);
[[nodiscard]] Status      setExportClockOverride(Context&, double frameSeconds);
[[nodiscard]] Status      clearExportClockOverride(Context&);
[[nodiscard]] Status      setExportEcoMode(Context&, bool enabled);
[[nodiscard]] Status      releaseRenderResources(Context&);

} // namespace render
} // namespace playback::game
