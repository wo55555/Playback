#include "EditorController.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/Replayer.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/commands/CommandFactory.h"
#include "playback/state/editing/models/CameraEntity.h"
#include "playback/utils/Log.h"
#include "playback/utils/PathUtf8.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <optional>
#include <string>
#include <utility>

namespace playback::state {

namespace {

using core::util::pathToUtf8;

void applyCurrentThirdPersonOrbit(state::editing::model::CameraKeyframe& key, core::replay::Replayer const& session) {
    auto const orbit              = session.thirdPersonOrbitSnapshot();
    key.mode                      = state::editing::model::CameraKeyframeMode::ThirdPerson;
    key.subject                   = session.userReplaySubjectChoice();
    key.thirdPersonCustom         = true;
    key.thirdPersonFollowRotation = false;
    key.thirdPersonCollideBlocks  = true;
    key.thirdPersonOffset         = {orbit.offset.x, orbit.offset.y, orbit.offset.z};
    key.thirdPersonDistance       = orbit.distance;
    key.thirdPersonYaw            = orbit.yaw;
    key.thirdPersonPitch          = orbit.pitch;
    key.thirdPersonRoll           = 0.0f;
    key.thirdPersonFov            = orbit.fov;
}

bool sameVec2(state::editing::model::Vec2 const& a, state::editing::model::Vec2 const& b) noexcept {
    return a.x == b.x && a.y == b.y;
}

bool sameVec3(state::editing::model::Vec3 const& a, state::editing::model::Vec3 const& b) noexcept {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

bool sameClip(state::editing::model::Clip const& a, state::editing::model::Clip const& b) noexcept {
    return a.id == b.id && a.replayFile == b.replayFile && a.inTick == b.inTick && a.outTick == b.outTick
        && a.trackTick == b.trackTick && a.exportEnabled == b.exportEnabled;
}

bool sameCameraKeyframe(
    state::editing::model::CameraKeyframe const& a,
    state::editing::model::CameraKeyframe const& b
) noexcept {
    return sameVec3(a.position, b.position) && a.yaw == b.yaw && a.pitch == b.pitch && a.roll == b.roll
        && a.fov == b.fov && a.mode == b.mode && a.interpolationType == b.interpolationType
        && sameVec2(a.bezierCtrl1, b.bezierCtrl1) && sameVec2(a.bezierCtrl2, b.bezierCtrl2)
        && a.subject == b.subject && a.ignoreClipSpeed == b.ignoreClipSpeed
        && a.thirdPersonCustom == b.thirdPersonCustom && a.thirdPersonDistance == b.thirdPersonDistance
        && a.thirdPersonYaw == b.thirdPersonYaw && a.thirdPersonPitch == b.thirdPersonPitch
        && a.thirdPersonRoll == b.thirdPersonRoll && a.thirdPersonFov == b.thirdPersonFov
        && sameVec3(a.thirdPersonOffset, b.thirdPersonOffset)
        && a.thirdPersonFollowRotation == b.thirdPersonFollowRotation
        && a.thirdPersonCollideBlocks == b.thirdPersonCollideBlocks && a.lookAtEnabled == b.lookAtEnabled
        && a.lookAtTarget == b.lookAtTarget && a.lookAtOffsetY == b.lookAtOffsetY;
}

bool sameCameraLimiter(
    std::optional<state::editing::model::CameraLimiter> const& a,
    std::optional<state::editing::model::CameraLimiter> const& b
) noexcept {
    if (a.has_value() != b.has_value()) return false;
    if (!a.has_value()) return true;
    return sameVec3(a->min, b->min) && sameVec3(a->max, b->max) && a->enabled == b->enabled;
}

bool sameCameraEntity(
    state::editing::model::CameraEntity const& a,
    state::editing::model::CameraEntity const& b
) noexcept {
    if (a.id != b.id || a.enabled != b.enabled || a.shake != b.shake || !sameCameraLimiter(a.limiter, b.limiter)
        || a.keysByTick.size() != b.keysByTick.size() || a.clips.size() != b.clips.size()) {
        return false;
    }
    for (auto itA = a.keysByTick.begin(), itB = b.keysByTick.begin(); itA != a.keysByTick.end(); ++itA, ++itB) {
        if (itA->first != itB->first || !sameCameraKeyframe(itA->second, itB->second)) return false;
    }
    for (size_t i = 0; i < a.clips.size(); ++i) {
        if (!sameClip(a.clips[i], b.clips[i])) return false;
    }
    return true;
}

bool sameSpeedKeyframe(
    state::editing::model::SpeedKeyframe const& a,
    state::editing::model::SpeedKeyframe const& b
) noexcept {
    return a.speed == b.speed && a.interpolationType == b.interpolationType
        && sameVec2(a.bezierCtrl1, b.bezierCtrl1) && sameVec2(a.bezierCtrl2, b.bezierCtrl2);
}

bool sameSpeedTrack(
    state::editing::model::SpeedTrack const& a,
    state::editing::model::SpeedTrack const& b
) noexcept {
    if (a.enabled != b.enabled || a.keysByTick.size() != b.keysByTick.size()) return false;
    for (auto itA = a.keysByTick.begin(), itB = b.keysByTick.begin(); itA != a.keysByTick.end(); ++itA, ++itB) {
        if (itA->first != itB->first || !sameSpeedKeyframe(itA->second, itB->second)) return false;
    }
    return true;
}

bool sameTimelapseTrack(
    state::editing::model::TimelapseTrack const& a,
    state::editing::model::TimelapseTrack const& b
) noexcept {
    return a.enabled == b.enabled && a.keysByTick == b.keysByTick;
}

bool sameCameraTracks(
    std::vector<state::editing::model::CameraEntity> const& a,
    std::vector<state::editing::model::CameraEntity> const& b
) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (!sameCameraEntity(a[i], b[i])) return false;
    }
    return true;
}

} // namespace

void EditorController::applyEditorAction(EditorAction const& action) {
    using namespace state::editing::command;

    std::string const                previousSceneId         = mProject.activeSceneId;
    int const                        previousTotalTicks      = mProject.totalTicks;
    std::optional<std::string> const previousPreviewCameraId = mPreviewCameraId;
    bool const                       previousPreviewFreeView = mPreviewFreeView;
    auto const                       previousCameras         = mProject.cameras;
    auto const                       previousSpeedTrack      = mProject.speedTrack;
    auto const                       previousTimelapseTrack  = mProject.timelapseTrack;
    state::editing::ClipOps::syncActiveSceneFromWorking(mProject);

    switch (action.type) {
    case EditorActionType::UndoEditorEdit: {
        size_t const steps = std::max<size_t>(1, action.historySteps);
        size_t       performed{};
        std::string  lastLabel;
        for (size_t i = 0; i < steps; ++i) {
            std::string stepLabel;
            if (!mCommandStack.undo(mProject, &stepLabel)) break;
            ++performed;
            lastLabel = std::move(stepLabel);
        }
        if (performed > 0) {
            ++mLastHistoryEvent.seq;
            mLastHistoryEvent.kind  = EditorHistoryEventKind::Undo;
            mLastHistoryEvent.label = std::move(lastLabel);
            mLastHistoryEvent.steps = performed;
        }
        break;
    }
    case EditorActionType::RedoEditorEdit: {
        size_t const steps = std::max<size_t>(1, action.historySteps);
        size_t       performed{};
        std::string  lastLabel;
        for (size_t i = 0; i < steps; ++i) {
            std::string stepLabel;
            if (!mCommandStack.redo(mProject, &stepLabel)) break;
            ++performed;
            lastLabel = std::move(stepLabel);
        }
        if (performed > 0) {
            ++mLastHistoryEvent.seq;
            mLastHistoryEvent.kind  = EditorHistoryEventKind::Redo;
            mLastHistoryEvent.label = std::move(lastLabel);
            mLastHistoryEvent.steps = performed;
        }
        break;
    }
    case EditorActionType::AddFreeCamera:
        mCommandStack.push(CommandFactory::createAddFreeCamera(action.name), mProject);
        break;
    case EditorActionType::AddCameraKeyframe: {
        if (action.keyframe) {
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, action.keyframe),
                mProject
            );
            break;
        }
        auto&                                        session     = mSession;
        int const                                    clampedTick = std::clamp(action.tick, 0, mProject.totalTicks);
        state::editing::model::CameraEntity const*   targetCam   = nullptr;
        state::editing::model::CameraKeyframe const* existingKey = nullptr;
        state::editing::model::CameraKeyframe const* prevKey     = nullptr;
        if (auto const camIt = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
            camIt != mProject.cameras.end()) {
            targetCam = &*camIt;
            if (auto const exact = camIt->keysByTick.find(clampedTick); exact != camIt->keysByTick.end()) {
                existingKey = &exact->second;
            }
            if (!camIt->keysByTick.empty()) {
                auto const upper = camIt->keysByTick.upper_bound(action.tick);
                if (upper != camIt->keysByTick.begin()) prevKey = &std::prev(upper)->second;
            }
        }

        auto const resolvePersonSubject = [&]() -> std::string {
            if (targetCam) {
                auto upper = targetCam->keysByTick.lower_bound(clampedTick);
                while (upper != targetCam->keysByTick.begin()) {
                    --upper;
                    if (upper->second.mode != state::editing::model::CameraKeyframeMode::Interpolated
                        && !upper->second.subject.empty()) {
                        return upper->second.subject;
                    }
                }
            }
            return session.userReplaySubjectChoice();
        };

        auto const buildThirdPersonOrbitKeyframe = [&]() {
            state::editing::model::CameraKeyframe key;
            if (existingKey) key = *existingKey;
            else if (auto captured = captureCameraKeyframe()) key = *captured;
            bool const preserveExistingCustom =
                existingKey && existingKey->mode == state::editing::model::CameraKeyframeMode::ThirdPerson
                && existingKey->thirdPersonCustom;
            bool const existingCollideBlocks = existingKey ? existingKey->thirdPersonCollideBlocks : true;
            applyCurrentThirdPersonOrbit(key, session);
            if (preserveExistingCustom) {
                key.thirdPersonCollideBlocks = existingCollideBlocks;
            } else if (!existingKey && prevKey
                       && prevKey->mode == state::editing::model::CameraKeyframeMode::ThirdPerson
                       && prevKey->thirdPersonCustom) {
                key.interpolationType        = prevKey->interpolationType;
                key.bezierCtrl1              = prevKey->bezierCtrl1;
                key.bezierCtrl2              = prevKey->bezierCtrl2;
                key.ignoreClipSpeed          = prevKey->ignoreClipSpeed;
                key.thirdPersonCollideBlocks = prevKey->thirdPersonCollideBlocks;
            }
            return key;
        };

        auto const requestedMode = action.value ? std::optional<state::editing::model::CameraKeyframeMode>{static_cast<
                                                      state::editing::model::CameraKeyframeMode>(action.kind)}
                                                : std::nullopt;
        if (requestedMode && *requestedMode != state::editing::model::CameraKeyframeMode::Interpolated) {
            state::editing::model::CameraKeyframe key;
            if (existingKey) key = *existingKey;
            else if (auto captured = captureCameraKeyframe()) key = *captured;
            key.mode = *requestedMode;
            if (key.subject.empty()) key.subject = resolvePersonSubject();
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, std::move(key)),
                mProject
            );
            break;
        }

        if (!requestedMode && session.isFollowingRecordedPlayer()) {
            if (session.isFollowThirdPerson()) {
                mCommandStack.push(
                    CommandFactory::createAddCameraKeyframe(action.id, clampedTick, buildThirdPersonOrbitKeyframe()),
                    mProject
                );
            } else {
                state::editing::model::CameraKeyframe key;
                if (existingKey) key = *existingKey;
                else if (auto captured = captureCameraKeyframe()) key = *captured;
                key.mode    = state::editing::model::CameraKeyframeMode::FirstPerson;
                key.subject = session.userReplaySubjectChoice();
                mCommandStack.push(
                    CommandFactory::createAddCameraKeyframe(action.id, clampedTick, std::move(key)),
                    mProject
                );
            }
            break;
        }

        auto const sampleTime = [&]() -> core::replay::ReplaySampleTime {
            if (auto const live = session.getEntityRenderSampleTime()) return *live;
            if (auto const live = session.getCameraRenderSampleTime()) return *live;
            return core::replay::ReplaySampleTime{std::max(0, action.tick), 1};
        }();

        if (!requestedMode && prevKey && prevKey->mode == state::editing::model::CameraKeyframeMode::ThirdPerson
            && prevKey->thirdPersonCustom) {
            state::editing::model::CameraKeyframe key;
            key.mode                      = state::editing::model::CameraKeyframeMode::ThirdPerson;
            key.thirdPersonCustom         = true;
            key.subject                   = prevKey->subject;
            key.thirdPersonFollowRotation = prevKey->thirdPersonFollowRotation;
            key.thirdPersonCollideBlocks  = prevKey->thirdPersonCollideBlocks;
            key.interpolationType         = prevKey->interpolationType;
            key.bezierCtrl1               = prevKey->bezierCtrl1;
            key.bezierCtrl2               = prevKey->bezierCtrl2;
            key.ignoreClipSpeed           = prevKey->ignoreClipSpeed;
            key.thirdPersonDistance       = prevKey->thirdPersonDistance;
            key.thirdPersonYaw            = prevKey->thirdPersonYaw;
            key.thirdPersonPitch          = prevKey->thirdPersonPitch;
            key.thirdPersonRoll           = prevKey->thirdPersonRoll;
            key.thirdPersonFov            = prevKey->thirdPersonFov;
            key.thirdPersonOffset         = prevKey->thirdPersonOffset;

            auto const freeCam    = session.captureClientCamera();
            auto const subjectEye = session.sampleEntityAnchor(sampleTime, key.subject);
            if (freeCam) {
                key.position = {
                    static_cast<float>(freeCam->x),
                    static_cast<float>(freeCam->y),
                    static_cast<float>(freeCam->z),
                };
                key.yaw   = freeCam->yaw;
                key.pitch = freeCam->pitch;
                key.roll  = freeCam->roll;
                key.fov   = freeCam->fov;
            }
            if (freeCam && subjectEye) {
                auto const params = keyframe::captureCustomThirdPersonFromFreeCamera(
                    freeCam->toRenderState(),
                    *subjectEye,
                    key.thirdPersonFollowRotation
                );
                key.thirdPersonOffset   = params.offset;
                key.thirdPersonDistance = params.distance;
                key.thirdPersonYaw      = params.yaw;
                key.thirdPersonPitch    = params.pitch;
                if (core::camera::hasSignificantRoll(params.roll)) key.thirdPersonRoll = params.roll;
                key.thirdPersonFov = params.fov;
            }
            playback::log::debug(
                mSession.context(),
                "Captured custom third-person keyframe (camera={}, tick={})",
                action.id,
                action.tick
            );
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, std::move(key)),
                mProject
            );
            break;
        }

        if (auto captured = captureCameraKeyframe()) {
            playback::log::debug(
                mSession.context(),
                "Captured camera keyframe (camera={}, tick={})",
                action.id,
                action.tick
            );
            // A person track's first key views whoever the user follows; later keys keep the previous subject.
            captured->subject =
                existingKey && !existingKey->subject.empty() ? existingKey->subject : session.userReplaySubjectChoice();
            if (existingKey && existingKey->mode == state::editing::model::CameraKeyframeMode::Interpolated) {
                captured->interpolationType = existingKey->interpolationType;
                captured->bezierCtrl1       = existingKey->bezierCtrl1;
                captured->bezierCtrl2       = existingKey->bezierCtrl2;
                captured->ignoreClipSpeed   = existingKey->ignoreClipSpeed;
            }
            if (prevKey && prevKey->mode == state::editing::model::CameraKeyframeMode::Interpolated
                && prevKey->lookAtEnabled) {
                captured->lookAtEnabled = true;
                captured->lookAtTarget  = prevKey->lookAtTarget;
                captured->lookAtOffsetY = prevKey->lookAtOffsetY;
            }
            mCommandStack.push(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, std::move(captured)),
                mProject
            );
        } else {
            playback::log::debug(
                mSession.context(),
                "Camera keyframe capture unavailable (camera={}, tick={}); using defaults",
                action.id,
                action.tick
            );
            mCommandStack.push(CommandFactory::createAddCameraKeyframe(action.id, action.tick), mProject);
        }
        break;
    }
    case EditorActionType::MoveCameraKeyframe:
        mCommandStack.push(
            CommandFactory::createMoveCameraKeyframe(action.id, action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::DeleteCameraKeyframe:
        mCommandStack.push(CommandFactory::createDeleteCameraKeyframe(action.id, action.tick), mProject);
        break;
    case EditorActionType::SetKeyframeMode:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeMode(
                action.id,
                action.tick,
                static_cast<state::editing::model::CameraKeyframeMode>(action.kind),
                mSession.userReplaySubjectChoice()
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeInterpolation:
        mCommandStack.push(
            CommandFactory::createSetKeyframeInterpolation(
                action.id,
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeBezierControls:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeBezierControls(
                action.id,
                action.tick,
                action.bezierCtrl1,
                action.bezierCtrl2
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframePosition:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframePosition(action.id, action.tick, action.position),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeRotation:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeRotation(action.id, action.tick, action.position),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeFov:
        mCommandStack.push(CommandFactory::createSetCameraKeyframeFov(action.id, action.tick, action.speed), mProject);
        break;
    case EditorActionType::SetKeyframeSubject:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeSubject(action.id, action.tick, action.secondaryId),
            mProject
        );
        break;
    case EditorActionType::SetCameraEnabled:
        mCommandStack.push(CommandFactory::createSetCameraEnabled(action.id, action.value), mProject);
        break;
    case EditorActionType::SetCameraLocked:
        mCommandStack.push(CommandFactory::createSetCameraLocked(action.id, action.value), mProject);
        break;
    case EditorActionType::SetCameraShake:
        mCommandStack.push(CommandFactory::createSetCameraShake(action.id, action.shake), mProject);
        break;
    case EditorActionType::RenameCamera:
        mCommandStack.push(CommandFactory::createRenameCamera(action.id, action.name), mProject);
        break;
    case EditorActionType::MoveCamera:
        mCommandStack.push(CommandFactory::createMoveCamera(action.id, action.kind), mProject);
        break;
    case EditorActionType::ClearCameraKeyframes:
        mCommandStack.push(CommandFactory::createClearCameraKeyframes(action.id), mProject);
        break;
    case EditorActionType::DeleteCamera:
        mCommandStack.push(CommandFactory::createDeleteCamera(action.id), mProject);
        break;
    case EditorActionType::MoveCameraKeyframes:
        mCommandStack.push(CommandFactory::createMoveCameraKeyframes(action.keyframeRefs, action.tick), mProject);
        break;
    case EditorActionType::DeleteCameraKeyframes:
        mCommandStack.push(CommandFactory::createDeleteCameraKeyframes(action.keyframeRefs), mProject);
        break;
    case EditorActionType::SetKeyframesMode:
        mCommandStack.push(
            CommandFactory::createSetKeyframesMode(
                action.keyframeRefs,
                static_cast<state::editing::model::CameraKeyframeMode>(action.kind),
                mSession.userReplaySubjectChoice()
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframesInterpolation:
        mCommandStack.push(
            CommandFactory::createSetKeyframesInterpolation(
                action.keyframeRefs,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframesSubject:
        mCommandStack.push(
            CommandFactory::createSetKeyframesSubject(action.keyframeRefs, action.secondaryId),
            mProject
        );
        break;
    case EditorActionType::AddCameraKeyframes:
        mCommandStack.push(CommandFactory::createAddCameraKeyframes(action.keyframeRefs), mProject);
        break;
    case EditorActionType::AddMarker:
        mCommandStack.push(CommandFactory::createAddMarker(action.id, action.tick, action.name), mProject);
        break;
    case EditorActionType::DeleteMarker:
        mCommandStack.push(CommandFactory::createDeleteMarker(action.id), mProject);
        break;
    case EditorActionType::MoveMarker:
        mCommandStack.push(CommandFactory::createMoveMarker(action.id, action.tick), mProject);
        break;
    case EditorActionType::RenameMarker:
        mCommandStack.push(CommandFactory::createRenameMarker(action.id, action.name), mProject);
        break;
    case EditorActionType::SetKeyframeIgnoreClipSpeed:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeIgnoreClipSpeed(action.id, action.tick, action.value),
            mProject
        );
        break;
    case EditorActionType::SetKeyframesIgnoreClipSpeed:
        mCommandStack.push(
            CommandFactory::createSetKeyframesIgnoreClipSpeed(action.keyframeRefs, action.value),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeThirdPersonSettings: {
        if (!action.keyframe) break;
        auto settings = *action.keyframe;
        if (auto const camIt = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
            camIt != mProject.cameras.end()) {
            if (auto const keyIt = camIt->keysByTick.find(std::clamp(action.tick, 0, mProject.totalTicks));
                keyIt != camIt->keysByTick.end()) {
                auto const& existing = keyIt->second;
                if (existing.mode == state::editing::model::CameraKeyframeMode::ThirdPerson
                    && existing.thirdPersonCustom && settings.thirdPersonCustom
                    && settings.thirdPersonFollowRotation != existing.thirdPersonFollowRotation) {
                    bool const onlyFollowRotationToggled = settings.thirdPersonDistance == existing.thirdPersonDistance
                                                        && settings.thirdPersonYaw == existing.thirdPersonYaw
                                                        && settings.thirdPersonPitch == existing.thirdPersonPitch
                                                        && settings.thirdPersonRoll == existing.thirdPersonRoll
                                                        && settings.thirdPersonFov == existing.thirdPersonFov
                                                        && settings.thirdPersonOffset.x == existing.thirdPersonOffset.x
                                                        && settings.thirdPersonOffset.y == existing.thirdPersonOffset.y
                                                        && settings.thirdPersonOffset.z == existing.thirdPersonOffset.z;
                    if (action.value || onlyFollowRotationToggled) {
                        auto const sampleTime =
                            mSession.getEntityRenderSampleTime().value_or(mSession.getCameraRenderSampleTime().value_or(
                                core::replay::ReplaySampleTime{std::max(0, action.tick), 1}
                            ));
                        if (auto const subjectEye = mSession.sampleEntityAnchor(sampleTime, existing.subject)) {
                            auto const converted = keyframe::convertThirdPersonFollowRotation(
                                *subjectEye,
                                existing.thirdPersonOffset,
                                existing.thirdPersonYaw,
                                existing.thirdPersonPitch,
                                existing.thirdPersonFollowRotation,
                                settings.thirdPersonFollowRotation
                            );
                            settings.thirdPersonOffset = converted.offset;
                            settings.thirdPersonYaw    = converted.yaw;
                            settings.thirdPersonPitch  = converted.pitch;
                        }
                    }
                }
            }
        }
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeThirdPersonSettings(action.id, action.tick, std::move(settings)),
            mProject
        );
        break;
    }
    case EditorActionType::SetKeyframesThirdPersonCustom:
        mCommandStack.push(
            CommandFactory::createSetKeyframesThirdPersonCustom(action.keyframeRefs, action.value),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeLookAt:
        mCommandStack.push(
            CommandFactory::createSetCameraKeyframeLookAt(
                action.id,
                action.tick,
                action.value,
                action.secondaryId,
                action.speed
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframesLookAt: {
        std::optional<float> const offsetY = (action.secondaryTick == 0 && std::isfinite(action.speed))
                                               ? std::optional<float>{action.speed}
                                               : std::nullopt;
        mCommandStack.push(
            CommandFactory::createSetKeyframesLookAt(action.keyframeRefs, action.value, action.secondaryId, offsetY),
            mProject
        );
        break;
    }
    case EditorActionType::CaptureKeyframeFromView: {
        auto const camIt = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
        if (camIt == mProject.cameras.end()) break;
        auto const keyIt = camIt->keysByTick.find(std::clamp(action.tick, 0, mProject.totalTicks));
        if (keyIt == camIt->keysByTick.end()) break;
        auto const freeCam = mSession.captureClientCamera();

        auto updated = keyIt->second;
        if (updated.mode == state::editing::model::CameraKeyframeMode::Interpolated) {
            if (!freeCam) break;
            updated.position = {
                static_cast<float>(freeCam->x),
                static_cast<float>(freeCam->y),
                static_cast<float>(freeCam->z),
            };
            updated.yaw   = freeCam->yaw;
            updated.pitch = freeCam->pitch;
            if (core::camera::hasSignificantRoll(freeCam->roll)) updated.roll = freeCam->roll;
            updated.fov = freeCam->fov;
            mCommandStack.push(
                CommandFactory::createUpdateCameraKeyframePose(action.id, action.tick, std::move(updated)),
                mProject
            );
        } else if (updated.mode == state::editing::model::CameraKeyframeMode::ThirdPerson
                   && updated.thirdPersonCustom) {
            if (mSession.isFollowingRecordedPlayer() && mSession.isFollowThirdPerson()
                && !updated.thirdPersonFollowRotation) {
                auto const orbit            = mSession.thirdPersonOrbitSnapshot();
                updated.thirdPersonOffset   = {orbit.offset.x, orbit.offset.y, orbit.offset.z};
                updated.thirdPersonDistance = orbit.distance;
                updated.thirdPersonYaw      = orbit.yaw;
                updated.thirdPersonPitch    = orbit.pitch;
                updated.thirdPersonFov      = orbit.fov;
                if (freeCam) {
                    updated.position = {
                        static_cast<float>(freeCam->x),
                        static_cast<float>(freeCam->y),
                        static_cast<float>(freeCam->z),
                    };
                    updated.yaw   = freeCam->yaw;
                    updated.pitch = freeCam->pitch;
                    updated.fov   = freeCam->fov;
                }
                mCommandStack.push(
                    CommandFactory::createUpdateCameraKeyframePose(action.id, action.tick, std::move(updated)),
                    mProject
                );
            } else if (freeCam) {
                auto const sampleTime =
                    mSession.getEntityRenderSampleTime().value_or(mSession.getCameraRenderSampleTime().value_or(
                        core::replay::ReplaySampleTime{std::max(0, action.tick), 1}
                    ));
                if (auto const subjectEye = mSession.sampleEntityAnchor(sampleTime, updated.subject)) {
                    auto const params = keyframe::captureCustomThirdPersonFromFreeCamera(
                        freeCam->toRenderState(),
                        *subjectEye,
                        updated.thirdPersonFollowRotation
                    );
                    updated.thirdPersonOffset   = params.offset;
                    updated.thirdPersonDistance = params.distance;
                    updated.thirdPersonYaw      = params.yaw;
                    updated.thirdPersonPitch    = params.pitch;
                    if (core::camera::hasSignificantRoll(params.roll)) updated.thirdPersonRoll = params.roll;
                    updated.thirdPersonFov = params.fov;
                    mCommandStack.push(
                        CommandFactory::createUpdateCameraKeyframePose(action.id, action.tick, std::move(updated)),
                        mProject
                    );
                }
            }
        }
        break;
    }
    case EditorActionType::AddClip:
        mCommandStack.push(
            CommandFactory::createAddClip(action.id, action.tick, action.secondaryTick, action.name),
            mProject
        );
        break;
    case EditorActionType::SplitClip:
        mCommandStack.push(CommandFactory::createSplitClip(action.id, action.tick, action.name), mProject);
        break;
    case EditorActionType::MoveAndTrimClip:
        mCommandStack.push(
            CommandFactory::createMoveAndTrimClip(action.id, action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::RenameClip:
        mCommandStack.push(CommandFactory::createRenameClip(action.id, action.name), mProject);
        break;
    case EditorActionType::SetClipLocked:
        mCommandStack.push(CommandFactory::createSetClipLocked(action.id, action.value), mProject);
        break;
    case EditorActionType::SetClipExportEnabled:
        mCommandStack.push(CommandFactory::createSetClipExportEnabled(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAllClipsExportEnabled:
        mCommandStack.push(CommandFactory::createSetAllClipsExportEnabled(action.value, action.id), mProject);
        break;
    case EditorActionType::ResetClipsToFullRange:
        mCommandStack.push(CommandFactory::createResetClipsToFullRange(action.id, action.name), mProject);
        break;
    case EditorActionType::DeleteClip:
        mCommandStack.push(CommandFactory::createDeleteClip(action.id), mProject);
        break;
    case EditorActionType::HealClipCuts:
        mCommandStack.push(CommandFactory::createHealClipCuts(action.clipCuts, action.keyframeRefs), mProject);
        break;
    case EditorActionType::AddScene:
        mCommandStack.push(CommandFactory::createAddScene(action.name), mProject);
        break;
    case EditorActionType::DuplicateScene:
        mCommandStack.push(CommandFactory::createDuplicateScene(action.id, action.name), mProject);
        break;
    case EditorActionType::RenameScene:
        mCommandStack.push(CommandFactory::createRenameScene(action.id, action.name), mProject);
        break;
    case EditorActionType::MoveScene:
        mCommandStack.push(CommandFactory::createMoveScene(action.id, action.kind), mProject);
        break;
    case EditorActionType::DeleteScene:
        mCommandStack.push(CommandFactory::createDeleteScene(action.id), mProject);
        break;
    case EditorActionType::SwitchScene:
        if (!action.id.empty() && action.id != mProject.activeSceneId
            && state::editing::ClipOps::findScene(mProject, action.id) != nullptr) {
            state::editing::ClipOps::syncActiveSceneFromWorking(mProject);
            mProject.activeSceneId = action.id;
            state::editing::ClipOps::loadWorkingFromActiveScene(mProject);
        }
        break;
    case EditorActionType::SetSceneExportRange:
        mCommandStack.push(CommandFactory::createSetSceneExportRange(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::AddSpeedTrack:
        mCommandStack.push(CommandFactory::createAddSpeedTrack(), mProject);
        break;
    case EditorActionType::RemoveSpeedTrack:
        mCommandStack.push(CommandFactory::createRemoveSpeedTrack(), mProject);
        break;
    case EditorActionType::AddSpeedKeyframe:
        mCommandStack.push(CommandFactory::createAddSpeedKeyframe(action.tick, action.speedValue), mProject);
        break;
    case EditorActionType::MoveSpeedKeyframe:
        mCommandStack.push(CommandFactory::createMoveSpeedKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::DeleteSpeedKeyframe:
        mCommandStack.push(CommandFactory::createDeleteSpeedKeyframe(action.tick), mProject);
        break;
    case EditorActionType::SetSpeedKeyframeValue:
        mCommandStack.push(CommandFactory::createSetSpeedKeyframeValue(action.tick, action.speedValue), mProject);
        break;
    case EditorActionType::SetSpeedKeyframeInterpolation:
        mCommandStack.push(
            CommandFactory::createSetSpeedKeyframeInterpolation(
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetSpeedKeyframeBezierControls:
        mCommandStack.push(
            CommandFactory::createSetSpeedKeyframeBezierControls(action.tick, action.bezierCtrl1, action.bezierCtrl2),
            mProject
        );
        break;
    case EditorActionType::SetSpeedTrackEnabled:
        mCommandStack.push(CommandFactory::createSetSpeedTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetSpeedTrackLocked:
        mCommandStack.push(CommandFactory::createSetSpeedTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearSpeedKeyframes:
        mCommandStack.push(CommandFactory::createClearSpeedKeyframes(), mProject);
        break;
    case EditorActionType::AddFreezeTrack:
        mCommandStack.push(CommandFactory::createAddFreezeTrack(), mProject);
        break;
    case EditorActionType::RemoveFreezeTrack:
        mCommandStack.push(CommandFactory::createRemoveFreezeTrack(), mProject);
        break;
    case EditorActionType::AddFreezeKeyframe:
        mCommandStack.push(CommandFactory::createAddFreezeKeyframe(action.tick, action.value, action.kind), mProject);
        break;
    case EditorActionType::MoveFreezeKeyframe:
        mCommandStack.push(CommandFactory::createMoveFreezeKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::DeleteFreezeKeyframe:
        mCommandStack.push(CommandFactory::createDeleteFreezeKeyframe(action.tick), mProject);
        break;
    case EditorActionType::SetFreezeKeyframe:
        mCommandStack.push(CommandFactory::createSetFreezeKeyframe(action.tick, action.value, action.kind), mProject);
        break;
    case EditorActionType::SetFreezeTrackEnabled:
        mCommandStack.push(CommandFactory::createSetFreezeTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetFreezeTrackLocked:
        mCommandStack.push(CommandFactory::createSetFreezeTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearFreezeKeyframes:
        mCommandStack.push(CommandFactory::createClearFreezeKeyframes(), mProject);
        break;
    case EditorActionType::AddTimelapseTrack:
        mCommandStack.push(CommandFactory::createAddTimelapseTrack(), mProject);
        break;
    case EditorActionType::RemoveTimelapseTrack:
        mCommandStack.push(CommandFactory::createRemoveTimelapseTrack(), mProject);
        break;
    case EditorActionType::AddTimelapseKeyframe:
        mCommandStack.push(CommandFactory::createAddTimelapseKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::MoveTimelapseKeyframe:
        mCommandStack.push(CommandFactory::createMoveTimelapseKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::DeleteTimelapseKeyframe:
        mCommandStack.push(CommandFactory::createDeleteTimelapseKeyframe(action.tick), mProject);
        break;
    case EditorActionType::SetTimelapseKeyframeOutputTicks:
        mCommandStack.push(
            CommandFactory::createSetTimelapseKeyframeOutputTicks(action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::SetTimelapseTrackEnabled:
        mCommandStack.push(CommandFactory::createSetTimelapseTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetTimelapseTrackLocked:
        mCommandStack.push(CommandFactory::createSetTimelapseTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearTimelapseKeyframes:
        mCommandStack.push(CommandFactory::createClearTimelapseKeyframes(), mProject);
        break;
    case EditorActionType::AddTimeOfDayTrack:
        mCommandStack.push(CommandFactory::createAddTimeOfDayTrack(), mProject);
        break;
    case EditorActionType::RemoveTimeOfDayTrack:
        mCommandStack.push(CommandFactory::createRemoveTimeOfDayTrack(), mProject);
        break;
    case EditorActionType::AddTimeOfDayKeyframe:
        mCommandStack.push(
            CommandFactory::createAddTimeOfDayKeyframe(
                action.tick,
                action.secondaryTick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::MoveTimeOfDayKeyframe:
        mCommandStack.push(CommandFactory::createMoveTimeOfDayKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::MoveTimeOfDayKeyframes:
        mCommandStack.push(CommandFactory::createMoveTimeOfDayKeyframes(action.ticks, action.secondaryTick), mProject);
        break;
    case EditorActionType::RemoveTimeOfDayKeyframe:
        mCommandStack.push(CommandFactory::createRemoveTimeOfDayKeyframe(action.tick), mProject);
        break;
    case EditorActionType::RemoveTimeOfDayKeyframes:
        mCommandStack.push(CommandFactory::createRemoveTimeOfDayKeyframes(action.ticks), mProject);
        break;
    case EditorActionType::SetTimeOfDayKeyframeValue:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframeValue(action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayKeyframeInterpolation:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframeInterpolation(
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayKeyframesInterpolation:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframesInterpolation(
                action.ticks,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayKeyframeBezier:
        mCommandStack.push(
            CommandFactory::createSetTimeOfDayKeyframeBezier(action.tick, action.bezierCtrl1, action.bezierCtrl2),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayTrackEnabled:
        mCommandStack.push(CommandFactory::createSetTimeOfDayTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetTimeOfDayTrackLocked:
        mCommandStack.push(CommandFactory::createSetTimeOfDayTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearTimeOfDayKeyframes:
        mCommandStack.push(CommandFactory::createClearTimeOfDayKeyframes(), mProject);
        break;
    case EditorActionType::SetDaytimeOverride:
        mCommandStack.push(CommandFactory::createSetSceneDaytimeOverride(action.value, action.tick), mProject);
        break;
    case EditorActionType::SetSkyOverride:
        mCommandStack.push(
            CommandFactory::createSetSceneSky(static_cast<state::editing::model::SkyMode>(action.kind), action.tick),
            mProject
        );
        break;
    case EditorActionType::SetWeatherOverride:
        mCommandStack.push(
            CommandFactory::createSetSceneWeatherOverride(
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::AddWeatherTrack:
        mCommandStack.push(CommandFactory::createAddWeatherTrack(), mProject);
        break;
    case EditorActionType::RemoveWeatherTrack:
        mCommandStack.push(CommandFactory::createRemoveWeatherTrack(), mProject);
        break;
    case EditorActionType::SetWeatherTrackEnabled:
        mCommandStack.push(CommandFactory::createSetWeatherTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetWeatherTrackLocked:
        mCommandStack.push(CommandFactory::createSetWeatherTrackLocked(action.value), mProject);
        break;
    case EditorActionType::AddWeatherKeyframe:
        mCommandStack.push(
            CommandFactory::createAddWeatherKeyframe(
                action.tick,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::RemoveWeatherKeyframe:
        mCommandStack.push(CommandFactory::createRemoveWeatherKeyframe(action.tick), mProject);
        break;
    case EditorActionType::RemoveWeatherKeyframes:
        mCommandStack.push(CommandFactory::createRemoveWeatherKeyframes(action.ticks), mProject);
        break;
    case EditorActionType::MoveWeatherKeyframe:
        mCommandStack.push(CommandFactory::createMoveWeatherKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::MoveWeatherKeyframes:
        mCommandStack.push(CommandFactory::createMoveWeatherKeyframes(action.ticks, action.secondaryTick), mProject);
        break;
    case EditorActionType::SetWeatherKeyframeValue:
        mCommandStack.push(
            CommandFactory::createSetWeatherKeyframeValue(
                action.tick,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetWeatherKeyframesValue:
        mCommandStack.push(
            CommandFactory::createSetWeatherKeyframesValue(
                action.ticks,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetEntityHidden:
        mCommandStack.push(CommandFactory::createSetEntityHidden(action.entityKeys, action.value), mProject);
        break;
    case EditorActionType::SetVisibilityFilter:
        if (action.visibility) {
            mCommandStack.push(CommandFactory::createSetVisibilityFilter(*action.visibility), mProject);
        }
        break;
    case EditorActionType::ShowAllEntities:
        mCommandStack.push(CommandFactory::createShowAllEntities(), mProject);
        break;
    case EditorActionType::AddAudioTrack:
        mCommandStack.push(CommandFactory::createAddAudioTrack(action.name), mProject);
        break;
    case EditorActionType::RemoveAudioTrack:
        mCommandStack.push(CommandFactory::createRemoveAudioTrack(action.id), mProject);
        break;
    case EditorActionType::RenameAudioTrack:
        mCommandStack.push(CommandFactory::createRenameAudioTrack(action.id, action.name), mProject);
        break;
    case EditorActionType::SetAudioTrackEnabled:
        mCommandStack.push(CommandFactory::createSetAudioTrackEnabled(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAudioTrackMuted:
        mCommandStack.push(CommandFactory::createSetAudioTrackMuted(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAudioTrackLocked:
        mCommandStack.push(CommandFactory::createSetAudioTrackLocked(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAudioTrackVolume:
        mCommandStack.push(CommandFactory::createSetAudioTrackVolume(action.id, action.volume), mProject);
        break;
    case EditorActionType::AddAudioClip:
        mCommandStack.push(
            CommandFactory::createAddAudioClip(action.id, pathToUtf8(action.path), action.tick, action.name),
            mProject
        );
        break;
    case EditorActionType::RemoveAudioClip:
        mCommandStack.push(CommandFactory::createRemoveAudioClip(action.id, action.secondaryId), mProject);
        break;
    case EditorActionType::MoveAudioClip:
        mCommandStack.push(CommandFactory::createMoveAudioClip(action.id, action.secondaryId, action.tick), mProject);
        break;
    case EditorActionType::SetAudioClipProps:
        mCommandStack.push(
            CommandFactory::createSetAudioClipProps(
                action.id,
                action.secondaryId,
                pathToUtf8(action.path),
                action.trimStartSeconds,
                action.durationSeconds,
                action.volume,
                action.muted
            ),
            mProject
        );
        break;
    case EditorActionType::SetPreviewCamera:
        mSession.setFollowRecordedPlayer(false);
        mPreviewCameraId.reset();
        mPreviewFreeView = false;
        if (std::ranges::any_of(mProject.cameras, [&](auto const& camera) {
                return camera.id == action.id && state::editing::model::isCameraRenderable(camera);
            })) {
            mPreviewCameraId = action.id;
        }
        break;
    case EditorActionType::ClearPreviewCamera:
        mSession.setFollowRecordedPlayer(false);
        mPreviewCameraId.reset();
        mPreviewFreeView = false;
        break;
    case EditorActionType::MoveViewToKeyframe: {
        auto const camera = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
        if (camera == mProject.cameras.end()) break;
        auto const key = camera->keysByTick.find(action.tick);
        if (key == camera->keysByTick.end()) break;
        mSession.setFollowRecordedPlayer(false);
        mPreviewCameraId.reset();
        if (mSession.isPaused()) mPreviewFreeView = true;
        auto const& pose       = key->second;
        auto const  sampleTime = mSession.getEntityRenderSampleTime().value_or(
            mSession.getCameraRenderSampleTime().value_or(core::replay::ReplaySampleTime{std::max(0, action.tick), 1})
        );
        if (pose.mode == state::editing::model::CameraKeyframeMode::ThirdPerson && pose.thirdPersonCustom) {
            if (auto const subjectEye = mSession.sampleEntityAnchor(sampleTime, pose.subject)) {
                auto result = keyframe::computeCustomThirdPersonPose(
                    *subjectEye,
                    pose.thirdPersonOffset,
                    pose.thirdPersonDistance,
                    pose.thirdPersonYaw,
                    pose.thirdPersonPitch,
                    pose.thirdPersonRoll,
                    pose.thirdPersonFov,
                    pose.thirdPersonFollowRotation
                );
                if (pose.thirdPersonCollideBlocks && pose.thirdPersonDistance > 0.0f) {
                    auto const clipped =
                        mSession.clipCameraRay(result.anchor, {result.camera.x, result.camera.y, result.camera.z});
                    result.camera.x = clipped.x;
                    result.camera.y = clipped.y;
                    result.camera.z = clipped.z;
                }
                mSession.requestParkObserver(result.camera);
            }
            break;
        }
        keyframe::CameraRenderState target{
            pose.position.x,
            pose.position.y,
            pose.position.z,
            pose.yaw,
            pose.pitch,
            pose.roll,
            pose.fov,
        };
        if (pose.mode == state::editing::model::CameraKeyframeMode::Interpolated && pose.lookAtEnabled) {
            if (auto const subjectEye = mSession.sampleEntityAnchor(sampleTime, pose.lookAtTarget)) {
                if (auto const aim = keyframe::aimAngles(
                        pose.position,
                        {subjectEye->x, subjectEye->y + pose.lookAtOffsetY, subjectEye->z}
                    )) {
                    target.yaw   = aim->first;
                    target.pitch = aim->second;
                }
            }
        }
        mSession.requestParkObserver(target);
        break;
    }
    default:
        break;
    }

    state::editing::ClipOps::syncActiveSceneFromWorking(mProject);

    if (mProject.activeSceneId != previousSceneId) mPreviewCameraId.reset();
    if (mPreviewCameraId && !std::ranges::any_of(mProject.cameras, [&](auto const& camera) {
            return camera.id == *mPreviewCameraId && state::editing::model::isCameraRenderable(camera);
        })) {
        mPreviewCameraId.reset();
    }
    bool const explicitCameraSelection = action.type == EditorActionType::SetPreviewCamera
                                      || action.type == EditorActionType::ClearPreviewCamera
                                      || action.type == EditorActionType::SwitchScene;
    bool const cameraTimelineChanged = explicitCameraSelection || mProject.activeSceneId != previousSceneId
                                    || mProject.totalTicks != previousTotalTicks
                                    || mPreviewCameraId != previousPreviewCameraId
                                    || mPreviewFreeView != previousPreviewFreeView
                                    || !sameCameraTracks(previousCameras, mProject.cameras)
                                    || !sameSpeedTrack(previousSpeedTrack, mProject.speedTrack)
                                    || !sameTimelapseTrack(previousTimelapseTrack, mProject.timelapseTrack);
    if (cameraTimelineChanged) {
        publishCameraTimeline();
    } else {
        mSession.setPreviewFreezeTrack(mProject.freezeTrack);
    }
}

} // namespace playback::state
