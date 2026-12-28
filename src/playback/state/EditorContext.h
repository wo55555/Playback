#pragma once

#include "playback/core/replay/PreviewFramePolicy.h"
#include "playback/state/EditorAction.h"
#include "playback/state/EditorState.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace playback::core::replay {
class Replayer;
}

namespace playback::state {

class EditorContext {
public:
    struct PreviewFlags {
        bool paused{}, previewFreeView{}, seekPending{};
    };

    explicit EditorContext(core::replay::Replayer const& replayer) noexcept : mReplayer(replayer) {}

    [[nodiscard]] EditorState snapshot() const;
    [[nodiscard]] PreviewFlags                       previewFlags() const noexcept;
    [[nodiscard]] bool                               editorVisible() const noexcept;
    [[nodiscard]] bool                               editorUiHidden() const noexcept;
    [[nodiscard]] bool                               followThirdPerson() const noexcept;
    [[nodiscard]] bool                               allowFreeCamThirdPerson() const noexcept;
    [[nodiscard]] bool                               followingRecordedPlayer() const noexcept;
    [[nodiscard]] float previewPartialTick() const noexcept;
    [[nodiscard]] core::replay::LiveRenderClockState liveRenderClock() const noexcept;
    // Owner thread only: third-person samples may query terrain. Pass the subject and mode already presented.
    [[nodiscard]] std::optional<keyframe::CameraTimelineSample> sampleFollowCamera(
        core::replay::PreviewFrameSamples const& samples,
        std::optional<int64_t>                   subjectId,
        bool                                     thirdPerson
    ) const;

    void publish(EditorState state);

    void submit(EditorAction action);

    void undo(size_t steps = 1);

    void redo(size_t steps = 1);

    [[nodiscard]] std::vector<EditorAction> takeActions();

    void reset();

private:
    void publishPreviewFlagsLocked() noexcept;

    core::replay::Replayer const& mReplayer;
    std::atomic<std::uint8_t>     mPreviewFlags{};
    mutable std::mutex        mMutex;
    EditorState               mState;
    std::vector<EditorAction> mPendingActions;
};

} // namespace playback::state
