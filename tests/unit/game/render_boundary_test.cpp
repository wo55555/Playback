#include "playback/game/Render.h"

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::game {
namespace {

TEST(RenderBoundaryTest, OnlyRegisteredRendererReceivesCurrentMetrics) {
    struct Overlay final : IOverlayRenderer {
        int            draws{};
        SurfaceMetrics last;
        void           onRenderOverlay(const SurfaceMetrics& metrics) override {
            ++draws;
            last = metrics;
        }
    } overlay;
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    fake::setSurfaceMetrics(ctx, {800, 600, 1.5f});
    const auto surface = std::get<SurfaceMetrics>(render::surfaceMetrics(ctx));
    EXPECT_EQ(surface.width, 800u);
    EXPECT_EQ(surface.height, 600u);
    EXPECT_FLOAT_EQ(surface.dpiScale, 1.5f);
    ASSERT_TRUE(isOk(render::registerOverlayRenderer(ctx, overlay)));
    fake::emitOverlayRender(ctx);
    EXPECT_EQ(overlay.draws, 1);
    EXPECT_EQ(overlay.last.width, surface.width);
    EXPECT_EQ(overlay.last.height, surface.height);
    EXPECT_FLOAT_EQ(overlay.last.dpiScale, surface.dpiScale);
    EXPECT_EQ(std::get<Error>(render::releaseRenderResources(ctx)).code, ErrorCode::Busy);
    ASSERT_TRUE(isOk(render::unregisterOverlayRenderer(ctx, overlay)));
    fake::emitOverlayRender(ctx);
    EXPECT_EQ(overlay.draws, 1);
    EXPECT_TRUE(isOk(render::releaseRenderResources(ctx)));
}

TEST(RenderBoundaryTest, SuccessfulCaptureReturnsOnePackedFrame) {
    std::vector<FrameCaptureReceipt> receipts;
    fake::ScopedFakeContext          ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto request = render::requestFrameCapture(ctx, {3, 2, 23, true}, [&](FrameCaptureReceipt receipt) {
        receipts.push_back(std::move(receipt));
    });
    const auto ticket  = std::get<Ticket>(request);
    EXPECT_EQ(render::pendingCaptureCount(ctx), 1u);
    EXPECT_TRUE(fake::completeNextFrameCapture(ctx));
    EXPECT_FALSE(fake::completeNextFrameCapture(ctx));
    ASSERT_EQ(receipts.size(), 1u);
    const auto& frame = receipts.front();
    EXPECT_EQ(frame.ticket.sequence, ticket.sequence);
    EXPECT_EQ(frame.ticket.generation, ticket.generation);
    EXPECT_EQ(frame.frameIndex, 23u);
    EXPECT_EQ(frame.error.code, ErrorCode::None);
    EXPECT_EQ(frame.width, 3u);
    EXPECT_EQ(frame.height, 2u);
    EXPECT_EQ(frame.rgbaBytes.size(), 24u);
    EXPECT_EQ(render::pendingCaptureCount(ctx), 0u);
    EXPECT_TRUE(system::isSettled(ctx));
}

TEST(RenderBoundaryTest, EvictionAndDrainCountEachCaptureThroughReceiptDelivery) {
    std::vector<FrameCaptureReceipt> receipts;
    std::vector<std::size_t>         counts;
    fake::ScopedFakeContext          ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    fake::setMaxPendingCaptures(ctx, 1);
    auto done = [&](FrameCaptureReceipt receipt) {
        receipts.push_back(std::move(receipt));
        counts.push_back(render::pendingCaptureCount(ctx));
    };
    const auto first  = std::get<Ticket>(render::requestFrameCapture(ctx, {2, 3, 10, false}, done));
    const auto second = std::get<Ticket>(render::requestFrameCapture(ctx, {2, 3, 11, false}, done));
    EXPECT_NE(first.sequence, second.sequence);
    ASSERT_EQ(receipts.size(), 1u);
    EXPECT_EQ(receipts[0].ticket.sequence, first.sequence);
    EXPECT_EQ(receipts[0].frameIndex, 10u);
    EXPECT_EQ(receipts[0].error.code, ErrorCode::Evicted);
    EXPECT_TRUE(receipts[0].rgbaBytes.empty());
    EXPECT_EQ(counts[0], 2u);
    EXPECT_EQ(render::pendingCaptureCount(ctx), 1u);
    EXPECT_FALSE(system::isSettled(ctx));
    EXPECT_TRUE(isOk(render::drainCaptures(ctx)));
    EXPECT_TRUE(isOk(render::drainCaptures(ctx)));
    EXPECT_FALSE(fake::completeNextFrameCapture(ctx));
    ASSERT_EQ(receipts.size(), 2u);
    EXPECT_EQ(receipts[1].ticket.sequence, second.sequence);
    EXPECT_EQ(receipts[1].frameIndex, 11u);
    EXPECT_EQ(receipts[1].error.code, ErrorCode::Cancelled);
    EXPECT_TRUE(receipts[1].rgbaBytes.empty());
    EXPECT_EQ(counts[1], 1u);
    EXPECT_EQ(render::pendingCaptureCount(ctx), 0u);
    EXPECT_TRUE(system::isSettled(ctx));
}

TEST(RenderBoundaryTest, ReleaseResetsExportClockAndEcoMode) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    ASSERT_TRUE(isOk(render::setExportClockOverride(ctx, 0.125)));
    EXPECT_DOUBLE_EQ(fake::exportClockOverride(ctx).value(), 0.125);
    EXPECT_TRUE(isOk(render::clearExportClockOverride(ctx)));
    EXPECT_FALSE(fake::exportClockOverride(ctx).has_value());
    EXPECT_TRUE(isOk(render::setExportClockOverride(ctx, 0.25)));
    EXPECT_TRUE(isOk(render::setExportEcoMode(ctx, true)));
    EXPECT_TRUE(fake::exportEcoMode(ctx));
    EXPECT_TRUE(isOk(render::releaseRenderResources(ctx)));
    EXPECT_FALSE(fake::exportClockOverride(ctx).has_value());
    EXPECT_FALSE(fake::exportEcoMode(ctx));
}

} // namespace
} // namespace playback::game
