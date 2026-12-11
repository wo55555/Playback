#include "playback/editor/ui/components/SubjectLabel.h"

#include "testing/test_framework.h"

#include <string>
#include <vector>

namespace playback {
namespace {

TEST(SubjectLabelTest, KeepsCachedNameWhenFollowedEntityIsUnloaded) {
    std::vector<state::ReplayEntityView> entities;
    entities.push_back({"entity:2", "Zombie", 4.0f, true, 0});

    auto const label = editor::ui::resolveSubjectLabel({}, entities, "entity:7", "Creeper", "Recorder", "Unnamed");

    EXPECT_EQ(label, "Creeper");
}

TEST(SubjectLabelTest, UsesLiveEntityLabelAheadOfTheCache) {
    std::vector<state::ReplayEntityView> entities;
    entities.push_back({"entity:7", "Charged Creeper", 2.0f, true, 0});

    auto const label = editor::ui::resolveSubjectLabel({}, entities, "entity:7", "Creeper", "Recorder", "Unnamed");

    EXPECT_EQ(label, "Charged Creeper");
}

TEST(SubjectLabelTest, FallsBackToChoiceIdWhenNoCachedNameExists) {
    auto const label = editor::ui::resolveSubjectLabel({}, {}, "entity:7", {}, "Recorder", "Unnamed");
    EXPECT_EQ(label, "entity:7");
}

} // namespace
} // namespace playback
