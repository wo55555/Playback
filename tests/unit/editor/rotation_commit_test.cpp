#include "playback/editor/ui/panels/RotationCommit.h"

#include "testing/test_framework.h"

namespace playback {
namespace {

TEST(RotationCommitTest, RollCommitKeepsTheYawPitchDraft) {
    auto const committed = editor::ui::rotationCommitValues(10.0f, -5.0f, 30.0f, true, 42.0f, -18.0f);

    EXPECT_FLOAT_EQ(committed[0], 42.0f);
    EXPECT_FLOAT_EQ(committed[1], -18.0f);
    EXPECT_FLOAT_EQ(committed[2], 30.0f);
}

TEST(RotationCommitTest, RollCommitUsesStoredYawPitchWhenNoDraftIsActive) {
    auto const committed = editor::ui::rotationCommitValues(10.0f, -5.0f, 190.0f, false, 42.0f, -18.0f);

    EXPECT_FLOAT_EQ(committed[0], 10.0f);
    EXPECT_FLOAT_EQ(committed[1], -5.0f);
    EXPECT_FLOAT_EQ(committed[2], 180.0f);
}

TEST(RotationCommitTest, RollCommitIgnoresANonFiniteDraftComponent) {
    auto const committed = editor::ui::rotationCommitValues(10.0f, -5.0f, -200.0f, true, 42.0f, INFINITY);

    EXPECT_FLOAT_EQ(committed[0], 42.0f);
    EXPECT_FLOAT_EQ(committed[1], -5.0f);
    EXPECT_FLOAT_EQ(committed[2], -180.0f);
}

} // namespace
} // namespace playback
