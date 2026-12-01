#pragma once

#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/state/editing/models/IEditCommand.h"
#include "playback/state/editing/models/SceneVisibility.h"

#include <optional>
#include <string>
#include <vector>

namespace playback::state::editing::command {

class SetEntityHidden final : public model::IEditCommand {
public:
    SetEntityHidden(std::vector<std::string> keys, bool hidden);
    void                      execute(model::EditorStateExt& state) override;
    void                      undo(model::EditorStateExt& state) override;
    [[nodiscard]] bool        didChange() const override { return mBefore.has_value(); }
    [[nodiscard]] std::string label() const override;

private:
    std::vector<std::string>             mKeys;
    bool                                 mHidden;
    std::optional<model::EditorStateExt> mBefore;
};

// Replaces the whole visibility struct, hidden entity list included.
class SetVisibilityFilter final : public model::IEditCommand {
public:
    explicit SetVisibilityFilter(model::SceneVisibility visibility);
    void                      execute(model::EditorStateExt& state) override;
    void                      undo(model::EditorStateExt& state) override;
    [[nodiscard]] bool        didChange() const override { return mBefore.has_value(); }
    [[nodiscard]] std::string label() const override;

private:
    model::SceneVisibility               mVisibility;
    std::optional<model::EditorStateExt> mBefore;
};

class ShowAllEntities final : public model::IEditCommand {
public:
    ShowAllEntities() = default;
    void                      execute(model::EditorStateExt& state) override;
    void                      undo(model::EditorStateExt& state) override;
    [[nodiscard]] bool        didChange() const override { return mBefore.has_value(); }
    [[nodiscard]] std::string label() const override;

private:
    std::optional<model::EditorStateExt> mBefore;
};

} // namespace playback::state::editing::command
