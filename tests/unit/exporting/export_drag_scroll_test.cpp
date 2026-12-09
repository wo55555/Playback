#include "playback/editor/ui/panels/ExportPageLayout.h"

#include "testing/test_framework.h"

namespace playback::editor::ui::export_layout {
namespace {

// 8 dp at scale 2 is 16 px. Movement stays under that until a case crosses it on purpose.
constexpr float kScale     = 2.0f;
constexpr float kThreshold = DragScroll::DefaultThresholdDp * kScale;

TEST(ExportDragScrollTest, StaysIdleBelowTheThreshold) {
    DragScroll scroll;
    EXPECT_FLOAT_EQ(scroll.update(true, 100.0f, false, kScale), 0.0f);
    EXPECT_FLOAT_EQ(scroll.update(true, 100.0f + kThreshold - 1.0f, false, kScale), 0.0f);
    EXPECT_FALSE(scroll.engaged());
}

TEST(ExportDragScrollTest, EngagesOnceTheThresholdIsCrossed) {
    DragScroll scroll;
    EXPECT_FLOAT_EQ(scroll.update(true, 100.0f, false, kScale), 0.0f);
    EXPECT_FLOAT_EQ(scroll.update(true, 100.0f + kThreshold, false, kScale), kThreshold);
    EXPECT_TRUE(scroll.engaged());
    // Later frames report only the movement since the previous frame, not since the press.
    EXPECT_FLOAT_EQ(scroll.update(true, 100.0f + kThreshold + 5.0f, false, kScale), 5.0f);
}

TEST(ExportDragScrollTest, ReleaseResetsSoTheNextPressStartsFresh) {
    DragScroll scroll;
    EXPECT_FLOAT_EQ(scroll.update(true, 40.0f, false, kScale), 0.0f);
    EXPECT_FLOAT_EQ(scroll.update(true, 40.0f + kThreshold, false, kScale), kThreshold);
    EXPECT_FLOAT_EQ(scroll.update(false, 40.0f + kThreshold, false, kScale), 0.0f);
    EXPECT_FALSE(scroll.engaged());

    // The old travel does not carry over: a short move on the new press is idle again.
    EXPECT_FLOAT_EQ(scroll.update(true, 200.0f, false, kScale), 0.0f);
    EXPECT_FLOAT_EQ(scroll.update(true, 200.0f + 4.0f, false, kScale), 0.0f);
    EXPECT_FALSE(scroll.engaged());
    EXPECT_FLOAT_EQ(scroll.update(true, 200.0f + kThreshold, false, kScale), kThreshold - 4.0f);
}

TEST(ExportDragScrollTest, ItemActiveBeforeEngagementBlocksTheScroll) {
    DragScroll scroll;
    EXPECT_FLOAT_EQ(scroll.update(true, 10.0f, true, kScale), 0.0f);
    EXPECT_FLOAT_EQ(scroll.update(true, 10.0f + kThreshold + 20.0f, true, kScale), 0.0f);
    // Leaving the control does not start a scroll that began on it.
    EXPECT_FLOAT_EQ(scroll.update(true, 10.0f + kThreshold + 40.0f, false, kScale), 0.0f);
    EXPECT_FALSE(scroll.engaged());
}

TEST(ExportDragScrollTest, ReportsNegativeMovementOnceEngaged) {
    DragScroll scroll;
    EXPECT_FLOAT_EQ(scroll.update(true, 80.0f, false, kScale), 0.0f);
    EXPECT_FLOAT_EQ(scroll.update(true, 80.0f - kThreshold, false, kScale), -kThreshold);
    EXPECT_FLOAT_EQ(scroll.update(true, 80.0f - kThreshold - 3.0f, false, kScale), -3.0f);
}

} // namespace
} // namespace playback::editor::ui::export_layout
