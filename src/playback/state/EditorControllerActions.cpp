#include "EditorController.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/Replayer.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/state/ControlContract.h"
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

std::optional<ControlError> EditorController::applyEditorAction(EditorAction const& action) {
    using namespace state::editing::command;

    auto const failInvalid = [](std::string reason) -> ControlError {
        return ControlError{
            .code          = std::string(kInvalidParams),
            .reason        = std::move(reason),
            .valid_options = {},
            .next_action   = "control.snapshot",
        };
    };
    auto const failNotReady = [](std::string reason) -> ControlError {
        return ControlError{
            .code          = std::string(kNotReady),
            .reason        = std::move(reason),
            .valid_options = {},
            .next_action   = "control.snapshot",
        };
    };
    bool       commandFailed = false;
    auto const pushCommand   = [&](std::unique_ptr<state::editing::model::IEditCommand> cmd,
                                 state::editing::model::EditorStateExt&               project) {
        if (!mCommandStack.push(std::move(cmd), project)) commandFailed = true;
    };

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
        if (performed == 0) {
            return failNotReady("Nothing to undo.");
        }
        ++mLastHistoryEvent.seq;
        mLastHistoryEvent.kind  = EditorHistoryEventKind::Undo;
        mLastHistoryEvent.label = std::move(lastLabel);
        mLastHistoryEvent.steps = performed;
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
        if (performed == 0) {
            return failNotReady("Nothing to redo.");
        }
        ++mLastHistoryEvent.seq;
        mLastHistoryEvent.kind  = EditorHistoryEventKind::Redo;
        mLastHistoryEvent.label = std::move(lastLabel);
        mLastHistoryEvent.steps = performed;
        break;
    }
    case EditorActionType::AddFreeCamera:
        pushCommand(CommandFactory::createAddFreeCamera(action.name), mProject);
        break;
    case EditorActionType::AddCameraKeyframe: {
        if (action.keyframe) {
            pushCommand(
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
            pushCommand(
                CommandFactory::createAddCameraKeyframe(action.id, action.tick, std::move(key)),
                mProject
            );
            break;
        }

        if (!requestedMode && session.isFollowingRecordedPlayer()) {
            if (session.isFollowThirdPerson()) {
                pushCommand(
                    CommandFactory::createAddCameraKeyframe(action.id, clampedTick, buildThirdPersonOrbitKeyframe()),
                    mProject
                );
            } else {
                state::editing::model::CameraKeyframe key;
                if (existingKey) key = *existingKey;
                else if (auto captured = captureCameraKeyframe()) key = *captured;
                key.mode    = state::editing::model::CameraKeyframeMode::FirstPerson;
                key.subject = session.userReplaySubjectChoice();
                pushCommand(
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
            pushCommand(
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
            pushCommand(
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
            pushCommand(CommandFactory::createAddCameraKeyframe(action.id, action.tick), mProject);
        }
        break;
    }
    case EditorActionType::MoveCameraKeyframe:
        pushCommand(
            CommandFactory::createMoveCameraKeyframe(action.id, action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::DeleteCameraKeyframe:
        pushCommand(CommandFactory::createDeleteCameraKeyframe(action.id, action.tick), mProject);
        break;
    case EditorActionType::SetKeyframeMode:
        pushCommand(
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
        pushCommand(
            CommandFactory::createSetKeyframeInterpolation(
                action.id,
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeBezierControls:
        pushCommand(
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
        pushCommand(
            CommandFactory::createSetCameraKeyframePosition(action.id, action.tick, action.position),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeRotation:
        pushCommand(
            CommandFactory::createSetCameraKeyframeRotation(action.id, action.tick, action.position),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeFov:
        pushCommand(CommandFactory::createSetCameraKeyframeFov(action.id, action.tick, action.speed), mProject);
        break;
    case EditorActionType::SetKeyframeSubject:
        pushCommand(
            CommandFactory::createSetCameraKeyframeSubject(action.id, action.tick, action.secondaryId),
            mProject
        );
        break;
    case EditorActionType::SetCameraEnabled:
        pushCommand(CommandFactory::createSetCameraEnabled(action.id, action.value), mProject);
        break;
    case EditorActionType::SetCameraLocked:
        pushCommand(CommandFactory::createSetCameraLocked(action.id, action.value), mProject);
        break;
    case EditorActionType::SetCameraShake:
        pushCommand(CommandFactory::createSetCameraShake(action.id, action.shake), mProject);
        break;
    case EditorActionType::RenameCamera:
        pushCommand(CommandFactory::createRenameCamera(action.id, action.name), mProject);
        break;
    case EditorActionType::MoveCamera:
        pushCommand(CommandFactory::createMoveCamera(action.id, action.kind), mProject);
        break;
    case EditorActionType::ClearCameraKeyframes:
        pushCommand(CommandFactory::createClearCameraKeyframes(action.id), mProject);
        break;
    case EditorActionType::DeleteCamera:
        pushCommand(CommandFactory::createDeleteCamera(action.id), mProject);
        break;
    case EditorActionType::MoveCameraKeyframes:
        pushCommand(CommandFactory::createMoveCameraKeyframes(action.keyframeRefs, action.tick), mProject);
        break;
    case EditorActionType::DeleteCameraKeyframes:
        pushCommand(CommandFactory::createDeleteCameraKeyframes(action.keyframeRefs), mProject);
        break;
    case EditorActionType::SetKeyframesMode:
        pushCommand(
            CommandFactory::createSetKeyframesMode(
                action.keyframeRefs,
                static_cast<state::editing::model::CameraKeyframeMode>(action.kind),
                mSession.userReplaySubjectChoice()
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframesInterpolation:
        pushCommand(
            CommandFactory::createSetKeyframesInterpolation(
                action.keyframeRefs,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetKeyframesSubject:
        pushCommand(
            CommandFactory::createSetKeyframesSubject(action.keyframeRefs, action.secondaryId),
            mProject
        );
        break;
    case EditorActionType::AddCameraKeyframes:
        pushCommand(CommandFactory::createAddCameraKeyframes(action.keyframeRefs), mProject);
        break;
    case EditorActionType::AddMarker:
        pushCommand(CommandFactory::createAddMarker(action.id, action.tick, action.name), mProject);
        break;
    case EditorActionType::DeleteMarker:
        pushCommand(CommandFactory::createDeleteMarker(action.id), mProject);
        break;
    case EditorActionType::MoveMarker:
        pushCommand(CommandFactory::createMoveMarker(action.id, action.tick), mProject);
        break;
    case EditorActionType::RenameMarker:
        pushCommand(CommandFactory::createRenameMarker(action.id, action.name), mProject);
        break;
    case EditorActionType::SetKeyframeIgnoreClipSpeed:
        pushCommand(
            CommandFactory::createSetCameraKeyframeIgnoreClipSpeed(action.id, action.tick, action.value),
            mProject
        );
        break;
    case EditorActionType::SetKeyframesIgnoreClipSpeed:
        pushCommand(
            CommandFactory::createSetKeyframesIgnoreClipSpeed(action.keyframeRefs, action.value),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeThirdPersonSettings: {
        if (!action.keyframe) return failInvalid("Missing keyframe payload for third-person settings.");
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
        pushCommand(
            CommandFactory::createSetCameraKeyframeThirdPersonSettings(action.id, action.tick, std::move(settings)),
            mProject
        );
        break;
    }
    case EditorActionType::SetKeyframesThirdPersonCustom:
        pushCommand(
            CommandFactory::createSetKeyframesThirdPersonCustom(action.keyframeRefs, action.value),
            mProject
        );
        break;
    case EditorActionType::SetKeyframeLookAt:
        pushCommand(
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
        pushCommand(
            CommandFactory::createSetKeyframesLookAt(action.keyframeRefs, action.value, action.secondaryId, offsetY),
            mProject
        );
        break;
    }
    case EditorActionType::CaptureKeyframeFromView: {
        auto const camIt = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
        if (camIt == mProject.cameras.end()) return failInvalid("Camera track does not exist.");
        auto const keyIt = camIt->keysByTick.find(std::clamp(action.tick, 0, mProject.totalTicks));
        if (keyIt == camIt->keysByTick.end()) return failInvalid("Camera keyframe does not exist at target tick.");
        auto const freeCam = mSession.captureClientCamera();

        auto updated = keyIt->second;
        if (updated.mode == state::editing::model::CameraKeyframeMode::Interpolated) {
            if (!freeCam) return failNotReady("Client camera pose is unavailable.");
            updated.position = {
                static_cast<float>(freeCam->x),
                static_cast<float>(freeCam->y),
                static_cast<float>(freeCam->z),
            };
            updated.yaw   = freeCam->yaw;
            updated.pitch = freeCam->pitch;
            if (core::camera::hasSignificantRoll(freeCam->roll)) updated.roll = freeCam->roll;
            updated.fov = freeCam->fov;
            pushCommand(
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
                pushCommand(
                    CommandFactory::createUpdateCameraKeyframePose(action.id, action.tick, std::move(updated)),
                    mProject
                );
            } else if (freeCam) {
                auto const sampleTime =
                    mSession.getEntityRenderSampleTime().value_or(mSession.getCameraRenderSampleTime().value_or(
                        core::replay::ReplaySampleTime{std::max(0, action.tick), 1}
                    ));
                auto const subjectEye = mSession.sampleEntityAnchor(sampleTime, updated.subject);
                if (!subjectEye) return failNotReady("Target subject anchor is unavailable.");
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
                pushCommand(
                    CommandFactory::createUpdateCameraKeyframePose(action.id, action.tick, std::move(updated)),
                    mProject
                );
            } else {
                return failNotReady("Client camera pose is unavailable.");
            }
        } else {
            return failInvalid("Keyframe mode does not support capturing pose from the current view.");
        }
        break;
    }
    case EditorActionType::AddClip:
        pushCommand(
            CommandFactory::createAddClip(action.id, action.tick, action.secondaryTick, action.name),
            mProject
        );
        break;
    case EditorActionType::SplitClip:
        pushCommand(CommandFactory::createSplitClip(action.id, action.tick, action.name), mProject);
        break;
    case EditorActionType::MoveAndTrimClip:
        pushCommand(
            CommandFactory::createMoveAndTrimClip(action.id, action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::RenameClip:
        pushCommand(CommandFactory::createRenameClip(action.id, action.name), mProject);
        break;
    case EditorActionType::SetClipLocked:
        pushCommand(CommandFactory::createSetClipLocked(action.id, action.value), mProject);
        break;
    case EditorActionType::SetClipExportEnabled:
        pushCommand(CommandFactory::createSetClipExportEnabled(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAllClipsExportEnabled:
        pushCommand(CommandFactory::createSetAllClipsExportEnabled(action.value, action.id), mProject);
        break;
    case EditorActionType::ResetClipsToFullRange:
        pushCommand(CommandFactory::createResetClipsToFullRange(action.id, action.name), mProject);
        break;
    case EditorActionType::DeleteClip:
        pushCommand(CommandFactory::createDeleteClip(action.id), mProject);
        break;
    case EditorActionType::HealClipCuts:
        pushCommand(CommandFactory::createHealClipCuts(action.clipCuts, action.keyframeRefs), mProject);
        break;
    case EditorActionType::AddScene:
        pushCommand(CommandFactory::createAddScene(action.name), mProject);
        break;
    case EditorActionType::DuplicateScene:
        pushCommand(CommandFactory::createDuplicateScene(action.id, action.name), mProject);
        break;
    case EditorActionType::RenameScene:
        pushCommand(CommandFactory::createRenameScene(action.id, action.name), mProject);
        break;
    case EditorActionType::MoveScene:
        pushCommand(CommandFactory::createMoveScene(action.id, action.kind), mProject);
        break;
    case EditorActionType::DeleteScene:
        pushCommand(CommandFactory::createDeleteScene(action.id), mProject);
        break;
    case EditorActionType::SwitchScene:
        if (action.id.empty() || state::editing::ClipOps::findScene(mProject, action.id) == nullptr) {
            return failInvalid("Target scene does not exist.");
        }
        if (action.id != mProject.activeSceneId) {
            state::editing::ClipOps::syncActiveSceneFromWorking(mProject);
            mProject.activeSceneId = action.id;
            state::editing::ClipOps::loadWorkingFromActiveScene(mProject);
        }
        break;
    case EditorActionType::SetSceneExportRange:
        pushCommand(CommandFactory::createSetSceneExportRange(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::AddSpeedTrack:
        pushCommand(CommandFactory::createAddSpeedTrack(), mProject);
        break;
    case EditorActionType::RemoveSpeedTrack:
        pushCommand(CommandFactory::createRemoveSpeedTrack(), mProject);
        break;
    case EditorActionType::AddSpeedKeyframe:
        pushCommand(CommandFactory::createAddSpeedKeyframe(action.tick, action.speedValue), mProject);
        break;
    case EditorActionType::MoveSpeedKeyframe:
        pushCommand(CommandFactory::createMoveSpeedKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::DeleteSpeedKeyframe:
        pushCommand(CommandFactory::createDeleteSpeedKeyframe(action.tick), mProject);
        break;
    case EditorActionType::SetSpeedKeyframeValue:
        pushCommand(CommandFactory::createSetSpeedKeyframeValue(action.tick, action.speedValue), mProject);
        break;
    case EditorActionType::SetSpeedKeyframeInterpolation:
        pushCommand(
            CommandFactory::createSetSpeedKeyframeInterpolation(
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetSpeedKeyframeBezierControls:
        pushCommand(
            CommandFactory::createSetSpeedKeyframeBezierControls(action.tick, action.bezierCtrl1, action.bezierCtrl2),
            mProject
        );
        break;
    case EditorActionType::SetSpeedTrackEnabled:
        pushCommand(CommandFactory::createSetSpeedTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetSpeedTrackLocked:
        pushCommand(CommandFactory::createSetSpeedTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearSpeedKeyframes:
        pushCommand(CommandFactory::createClearSpeedKeyframes(), mProject);
        break;
    case EditorActionType::AddFreezeTrack:
        pushCommand(CommandFactory::createAddFreezeTrack(), mProject);
        break;
    case EditorActionType::RemoveFreezeTrack:
        pushCommand(CommandFactory::createRemoveFreezeTrack(), mProject);
        break;
    case EditorActionType::AddFreezeKeyframe:
        pushCommand(CommandFactory::createAddFreezeKeyframe(action.tick, action.value, action.kind), mProject);
        break;
    case EditorActionType::MoveFreezeKeyframe:
        pushCommand(CommandFactory::createMoveFreezeKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::DeleteFreezeKeyframe:
        pushCommand(CommandFactory::createDeleteFreezeKeyframe(action.tick), mProject);
        break;
    case EditorActionType::SetFreezeKeyframe:
        pushCommand(CommandFactory::createSetFreezeKeyframe(action.tick, action.value, action.kind), mProject);
        break;
    case EditorActionType::SetFreezeTrackEnabled:
        pushCommand(CommandFactory::createSetFreezeTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetFreezeTrackLocked:
        pushCommand(CommandFactory::createSetFreezeTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearFreezeKeyframes:
        pushCommand(CommandFactory::createClearFreezeKeyframes(), mProject);
        break;
    case EditorActionType::AddTimelapseTrack:
        pushCommand(CommandFactory::createAddTimelapseTrack(), mProject);
        break;
    case EditorActionType::RemoveTimelapseTrack:
        pushCommand(CommandFactory::createRemoveTimelapseTrack(), mProject);
        break;
    case EditorActionType::AddTimelapseKeyframe:
        pushCommand(CommandFactory::createAddTimelapseKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::MoveTimelapseKeyframe:
        pushCommand(CommandFactory::createMoveTimelapseKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::DeleteTimelapseKeyframe:
        pushCommand(CommandFactory::createDeleteTimelapseKeyframe(action.tick), mProject);
        break;
    case EditorActionType::SetTimelapseKeyframeOutputTicks:
        pushCommand(
            CommandFactory::createSetTimelapseKeyframeOutputTicks(action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::SetTimelapseTrackEnabled:
        pushCommand(CommandFactory::createSetTimelapseTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetTimelapseTrackLocked:
        pushCommand(CommandFactory::createSetTimelapseTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearTimelapseKeyframes:
        pushCommand(CommandFactory::createClearTimelapseKeyframes(), mProject);
        break;
    case EditorActionType::AddTimeOfDayTrack:
        pushCommand(CommandFactory::createAddTimeOfDayTrack(), mProject);
        break;
    case EditorActionType::RemoveTimeOfDayTrack:
        pushCommand(CommandFactory::createRemoveTimeOfDayTrack(), mProject);
        break;
    case EditorActionType::AddTimeOfDayKeyframe:
        pushCommand(
            CommandFactory::createAddTimeOfDayKeyframe(
                action.tick,
                action.secondaryTick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::MoveTimeOfDayKeyframe:
        pushCommand(CommandFactory::createMoveTimeOfDayKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::MoveTimeOfDayKeyframes:
        pushCommand(CommandFactory::createMoveTimeOfDayKeyframes(action.ticks, action.secondaryTick), mProject);
        break;
    case EditorActionType::RemoveTimeOfDayKeyframe:
        pushCommand(CommandFactory::createRemoveTimeOfDayKeyframe(action.tick), mProject);
        break;
    case EditorActionType::RemoveTimeOfDayKeyframes:
        pushCommand(CommandFactory::createRemoveTimeOfDayKeyframes(action.ticks), mProject);
        break;
    case EditorActionType::SetTimeOfDayKeyframeValue:
        pushCommand(
            CommandFactory::createSetTimeOfDayKeyframeValue(action.tick, action.secondaryTick),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayKeyframeInterpolation:
        pushCommand(
            CommandFactory::createSetTimeOfDayKeyframeInterpolation(
                action.tick,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayKeyframesInterpolation:
        pushCommand(
            CommandFactory::createSetTimeOfDayKeyframesInterpolation(
                action.ticks,
                static_cast<state::editing::model::CameraInterpolationType>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayKeyframeBezier:
        pushCommand(
            CommandFactory::createSetTimeOfDayKeyframeBezier(action.tick, action.bezierCtrl1, action.bezierCtrl2),
            mProject
        );
        break;
    case EditorActionType::SetTimeOfDayTrackEnabled:
        pushCommand(CommandFactory::createSetTimeOfDayTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetTimeOfDayTrackLocked:
        pushCommand(CommandFactory::createSetTimeOfDayTrackLocked(action.value), mProject);
        break;
    case EditorActionType::ClearTimeOfDayKeyframes:
        pushCommand(CommandFactory::createClearTimeOfDayKeyframes(), mProject);
        break;
    case EditorActionType::SetDaytimeOverride:
        pushCommand(CommandFactory::createSetSceneDaytimeOverride(action.value, action.tick), mProject);
        break;
    case EditorActionType::SetSkyOverride:
        pushCommand(
            CommandFactory::createSetSceneSky(static_cast<state::editing::model::SkyMode>(action.kind), action.tick),
            mProject
        );
        break;
    case EditorActionType::SetWeatherOverride:
        pushCommand(
            CommandFactory::createSetSceneWeatherOverride(
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::AddWeatherTrack:
        pushCommand(CommandFactory::createAddWeatherTrack(), mProject);
        break;
    case EditorActionType::RemoveWeatherTrack:
        pushCommand(CommandFactory::createRemoveWeatherTrack(), mProject);
        break;
    case EditorActionType::SetWeatherTrackEnabled:
        pushCommand(CommandFactory::createSetWeatherTrackEnabled(action.value), mProject);
        break;
    case EditorActionType::SetWeatherTrackLocked:
        pushCommand(CommandFactory::createSetWeatherTrackLocked(action.value), mProject);
        break;
    case EditorActionType::AddWeatherKeyframe:
        pushCommand(
            CommandFactory::createAddWeatherKeyframe(
                action.tick,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::RemoveWeatherKeyframe:
        pushCommand(CommandFactory::createRemoveWeatherKeyframe(action.tick), mProject);
        break;
    case EditorActionType::RemoveWeatherKeyframes:
        pushCommand(CommandFactory::createRemoveWeatherKeyframes(action.ticks), mProject);
        break;
    case EditorActionType::MoveWeatherKeyframe:
        pushCommand(CommandFactory::createMoveWeatherKeyframe(action.tick, action.secondaryTick), mProject);
        break;
    case EditorActionType::MoveWeatherKeyframes:
        pushCommand(CommandFactory::createMoveWeatherKeyframes(action.ticks, action.secondaryTick), mProject);
        break;
    case EditorActionType::SetWeatherKeyframeValue:
        pushCommand(
            CommandFactory::createSetWeatherKeyframeValue(
                action.tick,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetWeatherKeyframesValue:
        pushCommand(
            CommandFactory::createSetWeatherKeyframesValue(
                action.ticks,
                static_cast<state::editing::model::WeatherOverride>(action.kind)
            ),
            mProject
        );
        break;
    case EditorActionType::SetEntityHidden:
        pushCommand(CommandFactory::createSetEntityHidden(action.entityKeys, action.value), mProject);
        break;
    case EditorActionType::SetVisibilityFilter:
        if (!action.visibility) {
            return failInvalid("Missing visibility filter payload.");
        }
        pushCommand(CommandFactory::createSetVisibilityFilter(*action.visibility), mProject);
        break;
    case EditorActionType::ShowAllEntities:
        pushCommand(CommandFactory::createShowAllEntities(), mProject);
        break;
    case EditorActionType::AddAudioTrack:
        pushCommand(CommandFactory::createAddAudioTrack(action.name), mProject);
        break;
    case EditorActionType::RemoveAudioTrack:
        pushCommand(CommandFactory::createRemoveAudioTrack(action.id), mProject);
        break;
    case EditorActionType::RenameAudioTrack:
        pushCommand(CommandFactory::createRenameAudioTrack(action.id, action.name), mProject);
        break;
    case EditorActionType::SetAudioTrackEnabled:
        pushCommand(CommandFactory::createSetAudioTrackEnabled(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAudioTrackMuted:
        pushCommand(CommandFactory::createSetAudioTrackMuted(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAudioTrackLocked:
        pushCommand(CommandFactory::createSetAudioTrackLocked(action.id, action.value), mProject);
        break;
    case EditorActionType::SetAudioTrackVolume:
        pushCommand(CommandFactory::createSetAudioTrackVolume(action.id, action.volume), mProject);
        break;
    case EditorActionType::AddAudioClip:
        pushCommand(
            CommandFactory::createAddAudioClip(action.id, pathToUtf8(action.path), action.tick, action.name),
            mProject
        );
        break;
    case EditorActionType::RemoveAudioClip:
        pushCommand(CommandFactory::createRemoveAudioClip(action.id, action.secondaryId), mProject);
        break;
    case EditorActionType::MoveAudioClip:
        pushCommand(CommandFactory::createMoveAudioClip(action.id, action.secondaryId, action.tick), mProject);
        break;
    case EditorActionType::SetAudioClipProps:
        pushCommand(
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
        if (!std::ranges::any_of(mProject.cameras, [&](auto const& camera) {
                return camera.id == action.id && state::editing::model::isCameraRenderable(camera);
            })) {
            return failInvalid("Preview camera does not exist or is not renderable.");
        }
        mSession.setFollowRecordedPlayer(false);
        mPreviewCameraId = action.id;
        mPreviewFreeView = false;
        break;
    case EditorActionType::ClearPreviewCamera:
        mSession.setFollowRecordedPlayer(false);
        mPreviewCameraId.reset();
        mPreviewFreeView = false;
        break;
    case EditorActionType::MoveViewToKeyframe: {
        auto const camera = std::ranges::find(mProject.cameras, action.id, &state::editing::model::CameraEntity::id);
        if (camera == mProject.cameras.end()) return failInvalid("Camera track does not exist.");
        auto const key = camera->keysByTick.find(action.tick);
        if (key == camera->keysByTick.end()) return failInvalid("Camera keyframe does not exist at target tick.");
        auto const& pose       = key->second;
        auto const  sampleTime = mSession.getEntityRenderSampleTime().value_or(
            mSession.getCameraRenderSampleTime().value_or(core::replay::ReplaySampleTime{std::max(0, action.tick), 1})
        );
        if (pose.mode == state::editing::model::CameraKeyframeMode::ThirdPerson && pose.thirdPersonCustom) {
            auto const subjectEye = mSession.sampleEntityAnchor(sampleTime, pose.subject);
            if (!subjectEye) return failNotReady("Target subject anchor is unavailable.");
            mSession.setFollowRecordedPlayer(false);
            mPreviewCameraId.reset();
            if (mSession.isPaused()) mPreviewFreeView = true;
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
            break;
        }
        mSession.setFollowRecordedPlayer(false);
        mPreviewCameraId.reset();
        if (mSession.isPaused()) mPreviewFreeView = true;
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
        return ControlError{std::string(kInvalidParams), "Unknown editor action", {}, "control.snapshot"};
    }

    if (commandFailed) {
        return failInvalid("Editor command was rejected or produced no change.");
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
    return std::nullopt;
}

} // namespace playback::state
