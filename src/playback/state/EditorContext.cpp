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

[[nodiscard]] bool vec2Equal(editing::model::Vec2 const& a, editing::model::Vec2 const& b) noexcept {
    return a.x == b.x && a.y == b.y;
}

[[nodiscard]] bool vec3Equal(editing::model::Vec3 const& a, editing::model::Vec3 const& b) noexcept {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

[[nodiscard]] bool cameraKeyframeEqual(
    editing::model::CameraKeyframe const& a,
    editing::model::CameraKeyframe const& b
) noexcept {
    return vec3Equal(a.position, b.position) && a.yaw == b.yaw && a.pitch == b.pitch && a.roll == b.roll
        && a.fov == b.fov && a.mode == b.mode && a.interpolationType == b.interpolationType
        && vec2Equal(a.bezierCtrl1, b.bezierCtrl1) && vec2Equal(a.bezierCtrl2, b.bezierCtrl2)
        && a.subject == b.subject && a.ignoreClipSpeed == b.ignoreClipSpeed
        && a.thirdPersonCustom == b.thirdPersonCustom && a.thirdPersonDistance == b.thirdPersonDistance
        && a.thirdPersonYaw == b.thirdPersonYaw && a.thirdPersonPitch == b.thirdPersonPitch
        && a.thirdPersonRoll == b.thirdPersonRoll && a.thirdPersonFov == b.thirdPersonFov
        && vec3Equal(a.thirdPersonOffset, b.thirdPersonOffset)
        && a.thirdPersonFollowRotation == b.thirdPersonFollowRotation
        && a.thirdPersonCollideBlocks == b.thirdPersonCollideBlocks && a.lookAtEnabled == b.lookAtEnabled
        && a.lookAtTarget == b.lookAtTarget && a.lookAtOffsetY == b.lookAtOffsetY;
}

[[nodiscard]] bool cameraEntityEqual(
    editing::model::CameraEntity const& a,
    editing::model::CameraEntity const& b
) noexcept {
    if (a.id != b.id || a.name != b.name || a.enabled != b.enabled || a.locked != b.locked
        || a.keysByTick.size() != b.keysByTick.size()) {
        return false;
    }
    auto itA = a.keysByTick.begin();
    auto itB = b.keysByTick.begin();
    for (; itA != a.keysByTick.end(); ++itA, ++itB) {
        if (itA->first != itB->first || !cameraKeyframeEqual(itA->second, itB->second)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool speedTrackEqual(editing::model::SpeedTrack const& a, editing::model::SpeedTrack const& b) noexcept {
    if (a.present != b.present || a.enabled != b.enabled || a.locked != b.locked
        || a.keysByTick.size() != b.keysByTick.size()) {
        return false;
    }
    auto itA = a.keysByTick.begin();
    auto itB = b.keysByTick.begin();
    for (; itA != a.keysByTick.end(); ++itA, ++itB) {
        if (itA->first != itB->first || itA->second.speed != itB->second.speed
            || itA->second.interpolationType != itB->second.interpolationType
            || !vec2Equal(itA->second.bezierCtrl1, itB->second.bezierCtrl1)
            || !vec2Equal(itA->second.bezierCtrl2, itB->second.bezierCtrl2)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool timeOfDayTrackEqual(
    editing::model::TimeOfDayTrack const& a,
    editing::model::TimeOfDayTrack const& b
) noexcept {
    if (a.present != b.present || a.enabled != b.enabled || a.locked != b.locked
        || a.keysByTick.size() != b.keysByTick.size()) {
        return false;
    }
    auto itA = a.keysByTick.begin();
    auto itB = b.keysByTick.begin();
    for (; itA != a.keysByTick.end(); ++itA, ++itB) {
        if (itA->first != itB->first || itA->second.timeOfDay != itB->second.timeOfDay
            || itA->second.interpolationType != itB->second.interpolationType
            || !vec2Equal(itA->second.bezierCtrl1, itB->second.bezierCtrl1)
            || !vec2Equal(itA->second.bezierCtrl2, itB->second.bezierCtrl2)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool projectSemanticChanged(
    std::shared_ptr<editing::model::EditorStateExt const> const& prev,
    std::shared_ptr<editing::model::EditorStateExt const> const& next
) noexcept {
    if (prev.get() == next.get()) return false;
    if (!prev || !next) return true;
    if (prev->projectName != next->projectName || prev->projectPath != next->projectPath
        || prev->activeSceneId != next->activeSceneId || prev->scenes.size() != next->scenes.size()
        || prev->cameras.size() != next->cameras.size() || prev->markers.size() != next->markers.size()
        || prev->audioTracks.size() != next->audioTracks.size() || prev->transitions.size() != next->transitions.size()
        || prev->daytimeOverrideEnabled != next->daytimeOverrideEnabled
        || prev->daytimeOverrideTicks != next->daytimeOverrideTicks || prev->weatherOverride != next->weatherOverride
        || prev->skyMode != next->skyMode || prev->skyColor != next->skyColor || prev->exportInTick != next->exportInTick
        || prev->exportOutTick != next->exportOutTick || !speedTrackEqual(prev->speedTrack, next->speedTrack)
        || prev->freezeTrack != next->freezeTrack || prev->timelapseTrack != next->timelapseTrack
        || !timeOfDayTrackEqual(prev->timeOfDayTrack, next->timeOfDayTrack)
        || prev->weatherTrack != next->weatherTrack) {
        return true;
    }
    for (size_t i = 0; i < prev->cameras.size(); ++i) {
        if (!cameraEntityEqual(prev->cameras[i], next->cameras[i])) return true;
    }
    return false;
}

[[nodiscard]] bool hasSemanticChange(EditorState const& prev, EditorState const& next) noexcept {
    auto const prevBrowserRev = prev.browser.snapshot ? prev.browser.snapshot->revision : 0u;
    auto const nextBrowserRev = next.browser.snapshot ? next.browser.snapshot->revision : 0u;
    return prev.replayVisible != next.replayVisible || prev.editorVisible != next.editorVisible
        || prev.hudVisible != next.hudVisible || prev.editorUiHidden != next.editorUiHidden
        || prev.paused != next.paused || prev.seekPending != next.seekPending
        || prev.followingRecordedPlayer != next.followingRecordedPlayer
        || prev.followThirdPerson != next.followThirdPerson
        || prev.allowFreeCamThirdPerson != next.allowFreeCamThirdPerson
        || prev.previewFreeView != next.previewFreeView || prev.timelinePreviewActive != next.timelinePreviewActive
        || prev.replaySubjectChoice != next.replaySubjectChoice || prev.replaySubjectLabel != next.replaySubjectLabel
        || prev.recordedGameVersion != next.recordedGameVersion || prev.activeCameraId != next.activeCameraId
        || prev.selectedCameraId != next.selectedCameraId
        || prev.activeReplayWorldName != next.activeReplayWorldName || prev.playbackSpeed != next.playbackSpeed
        || prev.totalTicks != next.totalTicks || prev.canUndo != next.canUndo || prev.canRedo != next.canRedo
        || prev.undoCount != next.undoCount || prev.redoCount != next.redoCount || prev.undoLabel != next.undoLabel
        || prev.redoLabel != next.redoLabel || prev.historyEvent.seq != next.historyEvent.seq
        || prev.persistence.dirty != next.persistence.dirty
        || prev.persistence.projectFile != next.persistence.projectFile
        || prev.persistence.error != next.persistence.error || prev.exportStatus.state != next.exportStatus.state
        || prev.exportStatus.error != next.exportStatus.error || prev.browser.visible != next.browser.visible
        || prev.browser.operation != next.browser.operation || prev.browser.error != next.browser.error
        || prevBrowserRev != nextBrowserRev || prev.cameraTimeline.get() != next.cameraTimeline.get()
        || projectSemanticChanged(prev.project, next.project);
}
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

bool EditorContext::isWaitingForScreenClose() const noexcept {
    return mReplayer.isWaitingForScreenClose();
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
    bool const       semanticChanged = !mHasPublished || hasSemanticChange(mState, state);
    mState                           = std::move(state);
    mHasPublished                    = true;
    if (semanticChanged) ++mRevision;
    mFrameSeq.fetch_add(1, std::memory_order_release);
    publishPreviewFlagsLocked();
}

std::uint64_t EditorContext::revision() const {
    std::scoped_lock lock(mMutex);
    return mRevision;
}

std::uint64_t EditorContext::frameSeq() const noexcept { return mFrameSeq.load(std::memory_order_acquire); }

void EditorContext::submit(EditorAction action) {
    CommandEnvelope env;
    env.action = std::move(action);
    submitCommand(std::move(env));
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
    mState        = {};
    mHasPublished = false;
    ++mRevision;
    publishPreviewFlagsLocked();
    mCommandLedger.reset();
}

} // namespace playback::state
