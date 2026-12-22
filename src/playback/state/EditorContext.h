#pragma once

#include "playback/state/EditorAction.h"
#include "playback/state/EditorState.h"

#include <cstddef>
#include <mutex>
#include <vector>

namespace playback::core::replay {
class Replayer;
}

namespace playback::state {

class EditorContext {
public:
    explicit EditorContext(core::replay::Replayer const& replayer) noexcept : mReplayer(replayer) {}

    [[nodiscard]] EditorState snapshot() const;
    [[nodiscard]] float previewPartialTick() const noexcept;

    void publish(EditorState state);

    void submit(EditorAction action);

    void undo(size_t steps = 1);

    void redo(size_t steps = 1);

    [[nodiscard]] std::vector<EditorAction> takeActions();

    void reset();

private:
    core::replay::Replayer const& mReplayer;
    mutable std::mutex        mMutex;
    EditorState               mState;
    std::vector<EditorAction> mPendingActions;
};

} // namespace playback::state
