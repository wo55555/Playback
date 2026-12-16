#include "playback/ports/IReplaySession.h"

#include <optional>
#include <type_traits>

#include "testing/fakes/fake_replay_session.h"
#include "testing/test_framework.h"

static_assert(std::is_abstract_v<playback::ports::IReplaySession>);
static_assert(!std::is_abstract_v<playback::testing::fakes::FakeReplaySession>);

TEST(ReplaySessionDefaultsTest, FakeTracksExportCameraAndTimeline) {
    playback::testing::fakes::FakeReplaySession fake;
    playback::ports::IReplaySession&            session = fake;

    EXPECT_FALSE(session.currentCameraViewpoint().has_value());
    EXPECT_FALSE(session.exportCameraViewpoint().has_value());
    session.setExportCameraViewpoint(playback::keyframe::CameraRenderState{});
    EXPECT_TRUE(session.exportCameraViewpoint().has_value());
    session.setExportCameraViewpoint(std::nullopt);
    EXPECT_FALSE(session.exportCameraViewpoint().has_value());
    session.updateExportObserver(playback::keyframe::CameraRenderState{});
    EXPECT_EQ(fake.observerUpdates, 1);

    EXPECT_TRUE(session.beginExportTimeline(12));
    EXPECT_EQ(fake.lastTimelineTick, 12);
    EXPECT_TRUE(session.beginExportCutSeek(24));
    EXPECT_EQ(fake.lastCutSeekTick, 24);
    EXPECT_TRUE(fake.lastCutSeekForced);
    fake.prepareTickSequence = {playback::ports::ReplayExportTickState::Waiting};
    EXPECT_EQ(session.prepareExportTick(24), playback::ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(session.prepareExportTick(24), playback::ports::ReplayExportTickState::Ready);
    EXPECT_TRUE(session.finishExportTimelineInitialization());
    session.endExportTimeline();
    EXPECT_EQ(fake.endTimelineCalls, 1);
    EXPECT_FALSE(session.isDimensionTransitionPending());
    EXPECT_FALSE(session.isReadyForExport());
}
