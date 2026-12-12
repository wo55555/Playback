#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/ProjectSerializer.h"
#include "playback/state/editing/commands/ClipCommands.h"
#include "playback/state/editing/commands/CommandFactory.h"
#include "playback/state/editing/commands/CommandStack.h"
#include "playback/state/editing/models/SceneVisibility.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace playback::state::editing;
using namespace playback::state::editing::command;
using namespace playback::state::editing::model;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

EditorStateExt makeTestState(int totalTicks = 200) {
    EditorStateExt state;
    state.totalTicks = totalTicks;
    CameraEntity cam;
    cam.id   = "cam_1";
    cam.name = "Camera 1";
    state.cameras.push_back(cam);
    ClipOps::ensureDefaultScene(state, "Scene 1", "Clip 1");
    return state;
}

void testSetHiddenSortsAndDedupes() {
    SceneVisibility visibility;
    CHECK(visibility.isDefault());
    CHECK(visibility.setHidden("42", true));
    CHECK(visibility.setHidden("", true));
    CHECK(visibility.setHidden("7", true));
    CHECK(!visibility.setHidden("42", true));
    CHECK(visibility.hiddenEntities == (std::vector<std::string>{"", "42", "7"}));
    CHECK(visibility.isHidden(""));
    CHECK(visibility.isHidden("42"));
    CHECK(!visibility.isHidden("4"));
    CHECK(!visibility.isDefault());

    CHECK(visibility.setHidden("42", false));
    CHECK(!visibility.setHidden("42", false));
    CHECK(!visibility.isHidden("42"));
    CHECK(visibility.hiddenEntities == (std::vector<std::string>{"", "7"}));

    SceneVisibility messy;
    messy.hiddenEntities = {"b", "a", "b", "c", "a"};
    messy.normalize();
    CHECK(messy.hiddenEntities == (std::vector<std::string>{"a", "b", "c"}));
}

void testSerializerRoundTrip() {
    EditorStateExt project = makeTestState(300);
    project.visibility.setHidden("uuid-a", true);
    project.visibility.setHidden("", true);
    project.visibility.hideParticles = true;
    project.visibility.hideXpOrbs    = true;
    ClipOps::syncActiveSceneFromWorking(project);

    Scene scene2;
    scene2.id   = "scene_2";
    scene2.name = "Scene 2";
    scene2.visibility.setHidden("-12345", true);
    scene2.visibility.hideHostileMobs   = true;
    scene2.visibility.hideOtherEntities = true;
    project.scenes.push_back(scene2);

    Scene scene3;
    scene3.id   = "scene_3";
    scene3.name = "Scene 3";
    project.scenes.push_back(scene3);

    std::string const jsonText = serializeProject(project);

    EditorStateExt loaded;
    std::string    error;
    CHECK(deserializeProject(jsonText, loaded, error));
    CHECK(error.empty());
    CHECK(loaded.scenes.size() == 3);
    CHECK(loaded.visibility == project.visibility);
    CHECK(loaded.scenes[0].visibility == project.visibility);
    CHECK(loaded.scenes[1].visibility == scene2.visibility);
    CHECK(loaded.scenes[2].visibility.isDefault());

    // Working copy edits that were not synced into the scene list still persist for the active scene.
    project.visibility.hidePlayers = true;
    EditorStateExt reloaded;
    CHECK(deserializeProject(serializeProject(project), reloaded, error));
    CHECK(reloaded.visibility.hidePlayers);
    CHECK(reloaded.scenes[0].visibility.hidePlayers);
}

void testLoadToleratesMissingAndInvalidFields() {
    std::string const payload = R"({
        "formatVersion": 2,
        "totalTicks": 100,
        "activeSceneId": "scene_1",
        "scenes": [
            { "id": "scene_1", "name": "Scene 1" },
            { "id": "scene_2", "name": "Scene 2", "visibility": "bogus" },
            { "id": "scene_3", "name": "Scene 3", "visibility": {
                "hiddenEntities": ["z", 5, "a", null, "z"],
                "hidePlayers": "yes",
                "hideParticles": true
            } }
        ]
    })";

    EditorStateExt loaded;
    std::string    error;
    CHECK(deserializeProject(payload, loaded, error));
    CHECK(loaded.scenes.size() == 3);
    CHECK(loaded.visibility.isDefault());
    CHECK(loaded.scenes[0].visibility.isDefault());
    CHECK(loaded.scenes[1].visibility.isDefault());
    CHECK(loaded.scenes[2].visibility.hiddenEntities == (std::vector<std::string>{"a", "z"}));
    CHECK(!loaded.scenes[2].visibility.hidePlayers);
    CHECK(loaded.scenes[2].visibility.hideParticles);

    std::string const legacyPayload = R"({ "formatVersion": 1, "totalTicks": 100 })";
    EditorStateExt    legacyLoaded;
    CHECK(deserializeProject(legacyPayload, legacyLoaded, error));
    CHECK(legacyLoaded.scenes.size() == 1);
    CHECK(legacyLoaded.visibility.isDefault());
    CHECK(legacyLoaded.scenes[0].visibility.isDefault());
}

void testSceneSwitchKeepsVisibility() {
    EditorStateExt state = makeTestState(200);
    state.visibility.setHidden("player-1", true);
    state.visibility.hideItemDrops = true;
    ClipOps::syncActiveSceneFromWorking(state);
    SceneVisibility const firstVisibility = state.visibility;

    AddScene add("Scene 2");
    add.execute(state);
    CHECK(add.didChange());
    CHECK(state.activeSceneId != "scene_1");
    CHECK(state.visibility.isDefault());
    std::string const secondId = state.activeSceneId;

    state.visibility.hideProjectiles       = true;
    SceneVisibility const secondVisibility = state.visibility;

    SwitchScene toFirst(state.scenes.front().id);
    toFirst.execute(state);
    CHECK(toFirst.didChange());
    CHECK(state.visibility == firstVisibility);

    SwitchScene toSecond(secondId);
    toSecond.execute(state);
    CHECK(state.visibility == secondVisibility);
    CHECK(ClipOps::findScene(state, state.scenes.front().id)->visibility == firstVisibility);

    toSecond.undo(state);
    CHECK(state.visibility == firstVisibility);
}

void testDuplicateSceneCopiesVisibility() {
    EditorStateExt state = makeTestState(200);
    state.visibility.setHidden("99", true);
    state.visibility.hidePassiveMobs = true;
    state.visibility.hideSpectators  = true;
    SceneVisibility const expected   = state.visibility;

    DuplicateScene duplicate(state.activeSceneId, "Copy");
    duplicate.execute(state);
    CHECK(duplicate.didChange());
    CHECK(state.scenes.size() == 2);
    CHECK(state.activeSceneId == state.scenes[1].id);
    CHECK(state.visibility == expected);
    CHECK(state.scenes[0].visibility == expected);
    CHECK(state.scenes[1].visibility == expected);

    state.visibility.setHidden("99", false);
    ClipOps::syncActiveSceneFromWorking(state);
    CHECK(state.scenes[0].visibility == expected);
    CHECK(!state.scenes[1].visibility.isHidden("99"));
}

void testSetEntityHiddenCommand() {
    EditorStateExt state = makeTestState(200);
    CommandStack   stack;

    CHECK(stack.push(CommandFactory::createSetEntityHidden({"entity:5", "uuid-b", "entity:5"}, true), state));
    CHECK(stack.undoCount() == 1);
    CHECK(stack.undoLabel() == "playback.refactorEditor.history.hideEntities");
    CHECK(state.visibility.hiddenEntities == (std::vector<std::string>{"entity:5", "uuid-b"}));
    CHECK(state.scenes[0].visibility == state.visibility);

    CHECK(!stack.push(CommandFactory::createSetEntityHidden({"uuid-b", "entity:5"}, true), state));
    CHECK(!stack.push(CommandFactory::createSetEntityHidden({}, true), state));
    CHECK(!stack.push(CommandFactory::createSetEntityHidden({"missing"}, false), state));
    CHECK(stack.undoCount() == 1);

    CHECK(stack.push(CommandFactory::createSetEntityHidden({"uuid-b", "missing"}, false), state));
    CHECK(stack.undoLabel() == "playback.refactorEditor.history.showEntities");
    CHECK(state.visibility.hiddenEntities == (std::vector<std::string>{"entity:5"}));

    CHECK(stack.undo(state));
    CHECK(state.visibility.hiddenEntities == (std::vector<std::string>{"entity:5", "uuid-b"}));
    CHECK(stack.undo(state));
    CHECK(state.visibility.isDefault());
    CHECK(state.scenes[0].visibility.isDefault());
    CHECK(!stack.canUndo());

    CHECK(stack.redo(state));
    CHECK(state.visibility.hiddenEntities == (std::vector<std::string>{"entity:5", "uuid-b"}));
    CHECK(state.scenes[0].visibility == state.visibility);
}

void testSetVisibilityFilterCommand() {
    EditorStateExt state = makeTestState(200);
    CommandStack   stack;

    SceneVisibility filter;
    filter.hideParticles   = true;
    filter.hideHostileMobs = true;
    filter.hiddenEntities  = {"b", "a", "b"};

    CHECK(stack.push(CommandFactory::createSetVisibilityFilter(filter), state));
    CHECK(stack.undoLabel() == "playback.refactorEditor.history.setVisibilityFilter");
    CHECK(state.visibility.hideParticles);
    CHECK(state.visibility.hideHostileMobs);
    CHECK(state.visibility.hiddenEntities == (std::vector<std::string>{"a", "b"}));
    CHECK(state.scenes[0].visibility == state.visibility);

    CHECK(!stack.push(CommandFactory::createSetVisibilityFilter(filter), state));
    CHECK(stack.undoCount() == 1);

    CHECK(stack.undo(state));
    CHECK(state.visibility.isDefault());
    CHECK(state.scenes[0].visibility.isDefault());
    CHECK(stack.redo(state));
    CHECK(state.visibility.hideParticles);
    CHECK(state.visibility.hiddenEntities == (std::vector<std::string>{"a", "b"}));
}

void testShowAllEntitiesCommand() {
    EditorStateExt state = makeTestState(200);
    CommandStack   stack;

    CHECK(!stack.push(CommandFactory::createShowAllEntities(), state));
    CHECK(!stack.canUndo());

    state.visibility.setHidden("entity:9", true);
    state.visibility.hideXpOrbs = true;
    ClipOps::syncActiveSceneFromWorking(state);
    SceneVisibility const before = state.visibility;

    CHECK(stack.push(CommandFactory::createShowAllEntities(), state));
    CHECK(stack.undoLabel() == "playback.refactorEditor.history.showAllEntities");
    // Only the per-entity hides are cleared; the render filter stays as it was.
    CHECK(state.visibility.hiddenEntities.empty() && state.visibility.hideXpOrbs);
    CHECK(state.scenes[0].visibility.hiddenEntities.empty() && state.scenes[0].visibility.hideXpOrbs);

    CHECK(stack.undo(state));
    CHECK(state.visibility == before);
    CHECK(state.scenes[0].visibility == before);
    CHECK(stack.redo(state));
    CHECK(state.visibility.hiddenEntities.empty() && state.visibility.hideXpOrbs);

    // With only a render filter off there is nothing for the command to do.
    CHECK(!stack.push(CommandFactory::createShowAllEntities(), state));
}

} // namespace

void runSceneVisibilityTests() {
    gFailureCount = 0;
    testSetHiddenSortsAndDedupes();
    testSerializerRoundTrip();
    testLoadToleratesMissingAndInvalidFields();
    testSceneSwitchKeepsVisibility();
    testDuplicateSceneCopiesVisibility();
    testSetEntityHiddenCommand();
    testSetVisibilityFilterCommand();
    testShowAllEntitiesCommand();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " SceneVisibility test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
