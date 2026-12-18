#include "playback/visuals/ReplayHudGameType.h"

#include "testing/test_framework.h"

namespace {

constexpr int UnknownGameType = -1;
constexpr int Survival        = 0;
constexpr int Creative        = 1;
constexpr int Spectator       = 6;

} // namespace

TEST(ReplayHudGameTypeTest, LeavesTheObserverHudAloneWhenTheHotbarIsHidden) {
    auto const mode = playback::visuals::drivenReplayHudGameType(true, Survival, true);
    EXPECT_FALSE(mode.has_value());
}

TEST(ReplayHudGameTypeTest, CopiesTheRecordedModeWhenTheHotbarIsShown) {
    auto const mode = playback::visuals::drivenReplayHudGameType(false, Creative, true);
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(*mode, Creative);
}

TEST(ReplayHudGameTypeTest, LeavesTheObserverHudAloneWhenTheRecordedModeIsUnknown) {
    auto const mode = playback::visuals::drivenReplayHudGameType(false, UnknownGameType, true);
    EXPECT_FALSE(mode.has_value());
}

TEST(ReplayHudGameTypeTest, ShowsSurvivalHudForAnotherPlayersSpectatorMode) {
    auto const mode = playback::visuals::drivenReplayHudGameType(false, Spectator, false);
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(*mode, Survival);
}

TEST(ReplayHudGameTypeTest, ShowsSurvivalHudWhenAnotherPlayersModeIsUnknown) {
    auto const mode = playback::visuals::drivenReplayHudGameType(false, UnknownGameType, false);
    ASSERT_TRUE(mode.has_value());
    EXPECT_EQ(*mode, Survival);
}
