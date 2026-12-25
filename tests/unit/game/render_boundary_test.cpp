#include "playback/game/caps/RenderAudioCap.h"

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::game {
namespace {

TEST(RenderBoundaryTest, SuccessfulCaptureReturnsOnePackedFrameWithTiming) {
    std::vector<FrameCaptureReceipt> receipts;
    fake::ScopedFakeContext          ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto guard = fake::advanceWorldGuard(ctx, 0);
    fake::setSurfaceMetrics(ctx, {800, 600, 1.5f});
    const auto surface = std::get<SurfaceMetrics>(render::surfaceMetrics(ctx));
    EXPECT_EQ(surface.width, 800u);
    EXPECT_EQ(surface.height, 600u);
    EXPECT_FLOAT_EQ(surface.dpiScale, 1.5f);
    FrameCaptureRequest request{CapturePurpose::Thumbnail, 3, 2, 23, 23, 60, 0xff00ff};
    auto                done   = [&](FrameCaptureReceipt receipt) { receipts.push_back(std::move(receipt)); };
    const auto          ticket = std::get<Ticket>(render::requestFrameCapture(ctx, guard, request, done));
    EXPECT_TRUE(receipts.empty());
    EXPECT_TRUE(fake::completeNextFrameCapture(ctx));
    EXPECT_FALSE(fake::completeNextFrameCapture(ctx));
    ASSERT_EQ(receipts.size(), 1u);
    const auto& frame = receipts.front();
    EXPECT_EQ(frame.ticket, ticket);
    EXPECT_EQ(frame.error.code, ErrorCode::None);
    EXPECT_EQ(frame.frameIndex, 23u);
    EXPECT_EQ(frame.ptsNumerator, 23);
    EXPECT_EQ(frame.ptsDenominator, 60);
    EXPECT_TRUE(frame.alphaKeyed);
    EXPECT_EQ(frame.width, 3u);
    EXPECT_EQ(frame.height, 2u);
    EXPECT_EQ(frame.rgbaBytes.size(), 24u);
}

TEST(RenderBoundaryTest, EvictionAndReleaseDeliverDistinctTerminalReceiptsOnce) {
    std::vector<FrameCaptureReceipt> receipts;
    fake::ScopedFakeContext          ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    fake::setMaxPendingCaptures(ctx, 1);
    const auto          guard = fake::advanceWorldGuard(ctx, 0);
    auto                done  = [&](FrameCaptureReceipt receipt) { receipts.push_back(std::move(receipt)); };
    FrameCaptureRequest request{CapturePurpose::Thumbnail, 2, 3, 10};
    const auto          first = std::get<Ticket>(render::requestFrameCapture(ctx, guard, request, done));
    ++request.frameIndex;
    const auto second = std::get<Ticket>(render::requestFrameCapture(ctx, guard, request, done));
    ASSERT_EQ(receipts.size(), 1u);
    EXPECT_EQ(receipts.front().ticket, first);
    EXPECT_EQ(receipts.front().error.code, ErrorCode::Evicted);
    ASSERT_TRUE(isOk(render::releaseRenderResources(ctx)));
    ASSERT_TRUE(isOk(render::releaseRenderResources(ctx)));
    EXPECT_FALSE(fake::completeNextFrameCapture(ctx));
    ASSERT_EQ(receipts.size(), 2u);
    EXPECT_EQ(receipts.back().ticket, second);
    EXPECT_EQ(receipts.back().error.code, ErrorCode::Cancelled);
    EXPECT_TRUE(receipts.back().rgbaBytes.empty());
}

TEST(RenderBoundaryTest, OfflineRenderOwnsExportCapacityAndEcoMode) {
    std::vector<FrameCaptureReceipt> frames;
    fake::ScopedFakeContext          ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto          guard = fake::advanceWorldGuard(ctx, 0);
    FrameCaptureRequest request{CapturePurpose::Export, 4, 2, 7};
    auto                capture = [&] {
        return render::requestFrameCapture(ctx, guard, request, [&](FrameCaptureReceipt r) { frames.push_back(r); });
    };
    EXPECT_EQ(std::get<Error>(capture()).code, ErrorCode::Unavailable);
    ASSERT_TRUE(isOk(render::beginOfflineRender(ctx, guard, {4, 2, 1, 1, true})));
    EXPECT_TRUE(fake::exportEcoMode(ctx));
    ASSERT_TRUE(isOk(capture()));
    EXPECT_EQ(std::get<Error>(capture()).code, ErrorCode::Busy);
    ASSERT_TRUE(isOk(render::endOfflineRender(ctx)));
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames.front().error.code, ErrorCode::Cancelled);
    EXPECT_FALSE(fake::exportEcoMode(ctx));
    EXPECT_FALSE(fake::exportClockOverride(ctx).has_value());
}

} // namespace
} // namespace playback::game
