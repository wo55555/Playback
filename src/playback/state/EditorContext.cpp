#include "EditorContext.h"

#include "playback/core/replay/Replayer.h"

#include <algorithm>
#include <utility>

namespace playback::state {

namespace {
static_assert(std::atomic<std::uint8_t>::is_always_lock_free);
enum PreviewBit : std::uint8_t {
    Paused                  = 1,
    FreeView                = 2,
    SeekPending             = 4,
    EditorVisible           = 8,
    EditorUiHidden          = 16,
    FollowThirdPerson       = 32,
    AllowFreeCamThirdPerson = 64,
};
} // namespace

EditorState EditorContext::snapshot() const {
    std::scoped_lock lock(mMutex);
    return mState;
}

EditorContext::PreviewFlags EditorContext::previewFlags() const noexcept {
    auto const bits = mPreviewFlags.load(std::memory_order_acquire);
    return {(bits & Paused) != 0, (bits & FreeView) != 0, (bits & SeekPending) != 0};
}

bool EditorContext::editorVisible() const noexcept {
    return (mPreviewFlags.load(std::memory_order_acquire) & EditorVisible) != 0;
}

bool EditorContext::editorUiHidden() const noexcept {
    return (mPreviewFlags.load(std::memory_order_acquire) & EditorUiHidden) != 0;
}

bool EditorContext::followThirdPerson() const noexcept {
    return (mPreviewFlags.load(std::memory_order_acquire) & FollowThirdPerson) != 0;
}

bool EditorContext::allowFreeCamThirdPerson() const noexcept {
    return (mPreviewFlags.load(std::memory_order_acquire) & AllowFreeCamThirdPerson) != 0;
}

bool EditorContext::followingRecordedPlayer() const noexcept {
    return mReplayer.isFollowingRecordedPlayer();
}

void EditorContext::publishPreviewFlagsLocked() noexcept {
    std::uint8_t bits{};
    if (mState.paused) bits |= Paused;
    if (mState.previewFreeView) bits |= FreeView;
    if (mState.seekPending) bits |= SeekPending;
    if (mState.editorVisible) bits |= EditorVisible;
    if (mState.editorUiHidden) bits |= EditorUiHidden;
    if (mState.followThirdPerson) bits |= FollowThirdPerson;
    if (mState.allowFreeCamThirdPerson) bits |= AllowFreeCamThirdPerson;
    mPreviewFlags.store(bits, std::memory_order_release);
}

float EditorContext::previewPartialTick() const noexcept {
    return mReplayer.previewPartialTick();
}

core::replay::LiveRenderClockState EditorContext::liveRenderClock() const noexcept {
    return mReplayer.liveRenderClock();
}

std::optional<keyframe::CameraTimelineSample> EditorContext::sampleFollowCamera(
    core::replay::PreviewFrameSamples const& samples,
    std::optional<int64_t>                   subjectId,
    bool                                     thirdPerson
) const {
    using Mode         = editing::model::CameraKeyframeMode;
    auto const& time   = samples.followTime;
    auto const& entity = samples.entityTime;
    if (!subjectId || samples.cameraPaused || !time || !entity || !time->isValid() || !entity->isValid()
        || !mReplayer.isActive() || mReplayer.isSeekPending()
        || mReplayer.exportPhase() != core::replay::ReplayExportTimelinePhase::Inactive)
        return std::nullopt;

    auto const tick    = mReplayer.getCurrentTick();
    auto const applied = mReplayer.appliedTick();
    if (time->floorTick() < tick || time->requiredAppliedTick() > mReplayer.getTotalTicks()
        || entity->floorTick() != std::max(0, applied - 1))
        return std::nullopt;

    auto const                     generation = keyframe::previewPoseGeneration();
    keyframe::CameraTimelineSample result;
    result.mode = thirdPerson ? Mode::ThirdPerson : Mode::FirstPerson;
    if (mReplayer.isFollowingRecordedPlayer()) {
        auto const pose = mReplayer.sampleManualFollowCamera(*entity, *subjectId, thirdPerson);
        if (!pose) return std::nullopt;
        result.state = *pose;
    } else {
        auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Preview);
        if (!timeline) return std::nullopt;
        auto const shot = timeline->shotAt(time->floorTick());
        if (!shot || shot.mode != result.mode || mReplayer.resolveReplaySubjectRawId(shot.subject) != subjectId)
            return std::nullopt;
        // At high speeds the camera clock may already have crossed an unpublished cut.
        if (time->floorTick() != tick) {
            auto const current = timeline->shotAt(tick);
            if (current.camera != shot.camera || current.mode != shot.mode || current.subject != shot.subject
                || current.thirdPersonCustom != shot.thirdPersonCustom)
                return std::nullopt;
        }
        result.cameraId = shot.camera->id;
        result.subject  = shot.subject;
        if (shot.isEvaluatorDriven()) {
            auto const evaluated = timeline->sample(*time, entity);
            // A missing target can make the evaluator fall through to a lower track.
            if (!evaluated || evaluated->cameraId != result.cameraId || evaluated->mode != result.mode
                || evaluated->subject != result.subject)
                return std::nullopt;
            result.state = evaluated->state;
        } else {
            auto const eye = mReplayer.sampleEntityAnchor(*entity, shot.subject);
            if (!eye) return std::nullopt;
            result.state = thirdPerson ? mReplayer.thirdPersonView(*eye) : *eye;
        }
    }
    if (!core::camera::isFiniteCameraState(result.state) || generation != keyframe::previewPoseGeneration()
        || mReplayer.isSeekPending())
        return std::nullopt;
    return result;
}

void EditorContext::publish(EditorState state) {
    std::scoped_lock lock(mMutex);
    mState = std::move(state);
    ++mRevision;
    publishPreviewFlagsLocked();
}

std::uint64_t EditorContext::revision() const {
    std::scoped_lock lock(mMutex);
    return mRevision;
}

void EditorContext::submit(EditorAction action) {
    submitCommand(CommandEnvelope{.action = std::move(action)});
}

void EditorContext::submitCommand(CommandEnvelope envelope) {
    std::scoped_lock lock(mMutex);
    mCommandLedger.submit(std::move(envelope), mRevision);
}

void EditorContext::undo(size_t steps) {
    EditorAction action;
    action.type         = EditorActionType::UndoEditorEdit;
    action.historySteps = std::max<size_t>(1, steps);
    submit(std::move(action));
}

void EditorContext::redo(size_t steps) {
    EditorAction action;
    action.type         = EditorActionType::RedoEditorEdit;
    action.historySteps = std::max<size_t>(1, steps);
    submit(std::move(action));
}

std::vector<EditorAction> EditorContext::takeActions() {
    std::scoped_lock lock(mMutex);
    return mCommandLedger.takeActions();
}

std::vector<CommandEnvelope> EditorContext::takeCommands() {
    std::scoped_lock lock(mMutex);
    return mCommandLedger.takeCommands();
}

void EditorContext::recordReceipt(CommandReceipt receipt, std::uint64_t payloadFingerprint) {
    std::scoped_lock lock(mMutex);
    mCommandLedger.recordReceipt(std::move(receipt), payloadFingerprint);
}

void EditorContext::releaseInFlight(std::string_view idempotencyKey) {
    if (idempotencyKey.empty()) return;
    std::scoped_lock lock(mMutex);
    mCommandLedger.releaseInFlight(idempotencyKey);
}

std::optional<CommandReceipt> EditorContext::findReceipt(std::string_view requestId) const {
    if (requestId.empty()) return std::nullopt;
    std::scoped_lock lock(mMutex);
    return mCommandLedger.findReceipt(requestId);
}

std::vector<CommandReceipt> EditorContext::takeReceipts() {
    std::scoped_lock lock(mMutex);
    return mCommandLedger.takeReceipts();
}

void EditorContext::reset() {
    std::scoped_lock lock(mMutex);
    mState = {};
    ++mRevision;
    publishPreviewFlagsLocked();
    mCommandLedger.reset();
}

} // namespace playback::state
