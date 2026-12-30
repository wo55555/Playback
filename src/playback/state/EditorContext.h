#pragma once

#include "playback/core/replay/PreviewFramePolicy.h"
#include "playback/state/CommandLedger.h"
#include "playback/state/ControlContract.h"
#include "playback/state/EditorAction.h"
#include "playback/state/EditorState.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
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
    [[nodiscard]] bool                               isWaitingForScreenClose() const noexcept;
    [[nodiscard]] float previewPartialTick() const noexcept;
    [[nodiscard]] core::replay::LiveRenderClockState liveRenderClock() const noexcept;
    // Owner thread only: third-person samples may query terrain. Pass the subject and mode already presented.
    [[nodiscard]] std::optional<keyframe::CameraTimelineSample> sampleFollowCamera(
        core::replay::PreviewFrameSamples const& samples,
        std::optional<int64_t>                   subjectId,
        bool                                     thirdPerson
    ) const;

    void publish(EditorState state);

    [[nodiscard]] std::uint64_t revision() const;

    [[nodiscard]] std::uint64_t frameSeq() const noexcept;

    void submit(EditorAction action);

    void submitCommand(CommandEnvelope envelope);

    void undo(size_t steps = 1);

    void redo(size_t steps = 1);

    [[nodiscard]] std::vector<EditorAction> takeActions();

    [[nodiscard]] std::vector<CommandEnvelope> takeCommands();

    void recordReceipt(CommandReceipt receipt, std::uint64_t payloadFingerprint = 0);

    void releaseInFlight(std::string_view idempotencyKey);

    [[nodiscard]] std::optional<CommandReceipt> findReceipt(std::string_view requestId) const;

    [[nodiscard]] std::vector<CommandReceipt> takeReceipts();

    void reset();

private:
    void publishPreviewFlagsLocked() noexcept;

    core::replay::Replayer const& mReplayer;
    std::atomic<std::uint8_t>     mPreviewFlags{};
    mutable std::mutex            mMutex;
    EditorState                   mState;
    std::uint64_t                 mRevision{0};
    std::atomic<std::uint64_t>    mFrameSeq{0};
    bool                          mHasPublished{false};
    CommandLedger                 mCommandLedger;
};

} // namespace playback::state
