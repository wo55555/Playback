#include "VisibilityCommands.h"

#include "playback/state/editing/ClipOps.h"

#include <utility>

namespace playback::state::editing::command {
namespace {

void restore(std::optional<model::EditorStateExt> const& before, model::EditorStateExt& state) {
    if (before) state = *before;
}

} // namespace

SetEntityHidden::SetEntityHidden(std::vector<std::string> keys, bool hidden)
: mKeys(std::move(keys)),
  mHidden(hidden) {}

void SetEntityHidden::execute(model::EditorStateExt& state) {
    mBefore.reset();
    if (mKeys.empty()) return;

    auto visibility = state.visibility;
    bool changed    = false;
    for (auto const& key : mKeys) changed |= visibility.setHidden(key, mHidden);
    if (!changed) return;

    ClipOps::syncActiveSceneFromWorking(state);
    mBefore          = state;
    state.visibility = std::move(visibility);
    ClipOps::syncActiveSceneFromWorking(state);
}

void        SetEntityHidden::undo(model::EditorStateExt& state) { restore(mBefore, state); }
std::string SetEntityHidden::label() const {
    return mHidden ? "playback.refactorEditor.history.hideEntities" : "playback.refactorEditor.history.showEntities";
}

SetVisibilityFilter::SetVisibilityFilter(model::SceneVisibility visibility) : mVisibility(std::move(visibility)) {
    mVisibility.normalize();
}

void SetVisibilityFilter::execute(model::EditorStateExt& state) {
    mBefore.reset();
    if (state.visibility == mVisibility) return;

    ClipOps::syncActiveSceneFromWorking(state);
    mBefore          = state;
    state.visibility = mVisibility;
    ClipOps::syncActiveSceneFromWorking(state);
}

void        SetVisibilityFilter::undo(model::EditorStateExt& state) { restore(mBefore, state); }
std::string SetVisibilityFilter::label() const { return "playback.refactorEditor.history.setVisibilityFilter"; }

void ShowAllEntities::execute(model::EditorStateExt& state) {
    mBefore.reset();
    // Render filters are reset in their own card; this only clears the hides set per entity.
    if (state.visibility.hiddenEntities.empty()) return;

    ClipOps::syncActiveSceneFromWorking(state);
    mBefore = state;
    state.visibility.hiddenEntities.clear();
    ClipOps::syncActiveSceneFromWorking(state);
}

void        ShowAllEntities::undo(model::EditorStateExt& state) { restore(mBefore, state); }
std::string ShowAllEntities::label() const { return "playback.refactorEditor.history.showAllEntities"; }

} // namespace playback::state::editing::command
