#include "playback/core/replay/WorldDriver.h"

#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/game/caps/WorldTypes.h"
#include "playback/keyframe/ThirdPersonPullBack.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace playback::core::replay {
namespace {

bool finitePosition(model::Vec3 const& p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }


uint64_t runtimeIdFor(ReplayEntityRoster const& roster, int64_t id) {
    return id == protocol::kRecordedPlayerUniqueId ? protocol::kRecordedPlayerRuntimeId
                                                   : roster.resolveRuntimeId(id).value_or(0);
}

std::optional<protocol::ContainerOpenHeader> screenHeader(uint16_t packetId, std::string_view payload) {
    if (packetId == protocol::PacketIds::ContainerOpen) {
        return protocol::parseContainerOpenHeader(payload);
    }
    protocol::ContainerOpenHeader header{};
    header.containerType = -1;
    if (packetId == protocol::PacketIds::UpdateTrade) {
        auto const trade = protocol::parseUpdateTradeHeader(payload);
        if (!trade) return std::nullopt;
        header.containerId    = trade->containerId;
        header.containerType  = trade->containerType;
        header.entityUniqueId = trade->entityUniqueId;
    } else if (packetId == protocol::PacketIds::UpdateEquip) {
        auto const equip = protocol::parseUpdateEquipHeader(payload);
        if (!equip) return std::nullopt;
        header.containerId    = equip->containerId;
        header.containerType  = equip->containerType;
        header.entityUniqueId = equip->entityUniqueId;
    } else if (packetId != protocol::PacketIds::ShowModalForm) return std::nullopt;
    return header;
}

bool sameCameraPose(std::optional<game::CameraPose> const& current, game::CameraPose const& target) noexcept {
    return current.has_value() && current->valid == target.valid
        && current->position.x == target.position.x && current->position.y == target.position.y
        && current->position.z == target.position.z && current->yaw == target.yaw
        && current->pitch == target.pitch && current->roll == target.roll && current->fov == target.fov;
}

// Matches SharedTypes::Legacy::ContainerType values that require a block entity at open position.
bool containerTypeNeedsBlockEntity(int containerType) noexcept {
    switch (containerType) {
    case 0:  // Container
    case 2:  // Furnace
    case 4:  // BrewingStand
    case 6:  // Dispenser
    case 7:  // Dropper
    case 8:  // Hopper
    case 27: // BlastFurnace
    case 28: // Smoker
        return true;
    default:
        return false;
    }
}

void notePreviewSkip(
    ReplayScreenPreviewState& state,
    game::ISystemCap&         system,
    uint16_t                  packetId,
    int                       openTick,
    std::string_view          action,
    bool                      markTried = false
) {
    if (state.shouldLogSkip(openTick, action)) {
        system.log(
            game::LogLevel::Info,
            std::format("screenPreview action={} screen={} openTick={}", action, screenPreviewKindName(packetId), openTick)
        );
    }
    state.noteSkipped(openTick, action, markTried);
}

} // namespace

LivePoseSample WorldDriver::readLivePose() const {
    auto result = mHost.camera().readPlayerPose(activeGuard());
    if (auto pose = std::get_if<game::PlayerPose>(&result)) return *pose;
    return {};
}

void WorldDriver::resetObserver(game::WorldGuard guard) {
    mObserver->invalidate();
    mPendingServerTarget.reset();
    if (mServerMove->load()) mServerMove = std::make_shared<std::atomic_bool>(false);
    mObserverGuard = guard;
}

game::Status WorldDriver::present(game::WorldGuard guard, game::Presentation const& request) {
    auto const current = activeGuard();
    if (mObserverGuard != game::WorldGuard{} && current != mObserverGuard) resetObserver(current);
    if (guard == game::WorldGuard{} || guard != current)
        return game::makeError(game::ErrorCode::StaleSession, {}, "applyPresentation", "Replay guard expired");
    // Camera and environment updates can resubmit a presentation copied before the last packet pump.
    auto const&        observer = request.observer;
    std::optional<int> slot;
    if (observer.followActive && observer.mirrorHud) {
        if (observer.followingRecorder) slot = mStreamer.recordedHotbarSlot();
        else slot = mStreamer.hotbarSlotForRuntimeId(observer.followedRuntimeId);
    }
    std::optional<game::Presentation> refreshed;
    if (observer.recordedHotbarSlot != slot) refreshed.emplace(request).observer.recordedHotbarSlot = slot;
    auto status = mHost.camera().applyPresentation(guard, refreshed ? *refreshed : request);
    // A copied presentation can also lose a mirror between the sample and capture. Each retry
    // removes a requested feature, keeping the camera and independent body hide intact.
    while (auto const* error = game::errorOf(status)) {
        auto const& view = refreshed ? *refreshed : request;
        if (error->code != game::ErrorCode::Unavailable || !view.observer.followActive || view.camera.thirdPerson)
            break;
        bool const mirrorError =
            error->primitive == "observerSkinHud" && (view.observer.mirrorSkin || view.observer.mirrorHud);
        bool const handsCap = mHost.clientSession().capabilityBits().has(game::CapBit::FirstPersonHands);
        bool const handsError =
            handsCap && error->primitive == "firstPersonHands" && view.visibility.firstPersonHandsVisible;
        if (!mirrorError && !handsError) break;
        report(status);
        if (!refreshed) refreshed.emplace(request);
        if (mirrorError) {
            refreshed->observer.mirrorSkin = refreshed->observer.mirrorHud = false;
            refreshed->observer.recordedHotbarSlot.reset();
        }
        if (handsError) refreshed->visibility.firstPersonHandsVisible = false;
        status = mHost.camera().applyPresentation(guard, *refreshed);
    }
    if (game::isOk(status)) {
        if (request.camera.clearMode == game::ClearCameraMode::RestoreAndCancel) resetObserver(guard);
        if (refreshed) mPresentation = std::move(*refreshed);
        else mPresentation = request;
        // A clear is a one-shot request, even when later updates copy this presentation.
        mPresentation.camera.clearMode = game::ClearCameraMode::ParkAtPose;
    }
    return status;
}

bool WorldDriver::commit(game::Presentation next) {
    // A paused world-time refresh otherwise replaces the park fraction with the daylight fraction.
    if (!next.observer.followActive && next.camera.mode == game::CameraMode::Override && !mSeekDrainActive
        && shouldFreezeLevel()) {
        auto const previous = mPresentation.environment.partialTickOverride;
        if (!mPresentation.observer.followActive && mPresentation.camera.mode == game::CameraMode::Override) {
            if (previous) next.environment.partialTickOverride = previous;
        } else if (next.environment.partialTickOverride == previous) {
            // Camera updates copy the presentation, including the native or follow fraction.
            next.environment.partialTickOverride.reset();
        }
    }
    auto status = present(activeGuard(), next);
    report(status);
    return game::isOk(status);
}

bool WorldDriver::clearCameraOverride(game::ClearCameraMode mode) {
    auto next = mPresentation;
    if (next.camera.mode == game::CameraMode::Override && !next.observer.followActive && !mSeekDrainActive
        && shouldFreezeLevel()) {
        next.environment.partialTickOverride.reset();
    }
    next.camera = {.mode = game::CameraMode::NativeFree, .pose = std::nullopt, .clearMode = mode};
    if (!commit(std::move(next))) return false;
    if (mode != game::ClearCameraMode::RestoreAndCancel && !mObserver->hasPending()) mObserver->invalidate();
    return true;
}
void WorldDriver::setThirdPerson(bool enabled) {
    auto const& obs = mPresentation.observer;
    syncNativeFollowPresentation(obs.subjectActorId, obs.followActive, obs.followingRecorder, enabled);
}
void WorldDriver::setHudHidden(bool hidden) {
    if (hidden == mPresentation.visibility.hideHud) return;
    auto next               = mPresentation;
    next.visibility.hideHud = hidden;
    if (commit(std::move(next))) publishCompatSnapshot();
}


void WorldDriver::syncNativeFollowPresentation(
    std::optional<int64_t> subjectId,
    bool                   followActive,
    bool                   followingRecorder,
    bool                   thirdPerson
) {
    if (followActive && followingRecorder && !subjectId) subjectId = protocol::kRecordedPlayerUniqueId;
    applyFollowPresentation(mPresentation, subjectId, followActive, thirdPerson);
}

WorldDriver::SubjectBinding WorldDriver::resolveSubjectBinding(std::optional<int64_t> subjectId) const {
    auto const kind = classifyCameraSubject(subjectId, false);
    if (kind == CameraSubjectKind::None) return {kind, 0};
    if (kind == CameraSubjectKind::Recorder) return {kind, protocol::kRecordedPlayerRuntimeId};
    auto const roster = mStreamer.roster();
    return {classifyCameraSubject(subjectId, roster.isKnownPlayer(*subjectId)), runtimeIdFor(roster, *subjectId)};
}

bool WorldDriver::applyFollowPresentation(
    game::Presentation next, std::optional<int64_t> subjectId, bool followActive, bool thirdPerson
) {
    auto const bits = mHost.clientSession().capabilityBits();
    if (!followActive) subjectId.reset();
    auto const [kind, id] = resolveSubjectBinding(subjectId);
    auto const policy     = evaluateFollowSubjectPolicy(followActive, thirdPerson);
    bool const playerView = policy.hideSubject && isPlayerSubject(kind);
    bool const mirror     = bits.has(game::CapBit::ObserverSkinHud) && playerView;
    next.observer = {subjectId, id, followActive, kind == CameraSubjectKind::Recorder, mirror, mirror, std::nullopt};
    next.camera.thirdPerson = thirdPerson;
    if (next.camera.pose)
        next.camera.mode = mExportTimelineActive ? game::CameraMode::ExportDriven
                         : policy.thirdPerson    ? game::CameraMode::FollowThirdPerson
                                                 : game::CameraMode::Override;
    // An explicit actor choice can resolve before the roster has its runtime ID.
    next.visibility.hideSubject = bits.has(game::CapBit::SubjectHidden) && policy.hideSubject
                               && kind != CameraSubjectKind::None;
    // True is the native default: platforms without the hand hook reject an explicit suppression.
    next.visibility.firstPersonHandsVisible =
        !bits.has(game::CapBit::FirstPersonHands) || !followActive || playerView;
    if (!commit(std::move(next))) return false;
    publishCompatSnapshot();
    return true;
}
void WorldDriver::resetNativeFollowPresentation() {
    if (mPresentation.observer.followActive || mPresentation.observer.subjectActorId)
        syncNativeFollowPresentation({}, false, false, false);
}

void WorldDriver::onExportCompatCameraChanged(model::CameraKeyframeMode mode, std::optional<std::string_view> subject) {
    mExportCameraMode = mode;
    if (subject) mExportCameraSubject.emplace(*subject);
    else mExportCameraSubject.reset();
    publishCompatSnapshot();
}

game::CameraPose WorldDriver::cameraPose(keyframe::CameraRenderState const& pose) const {
    auto const bits = mHost.clientSession().capabilityBits();
    return {
        {pose.x, pose.y, pose.z},
        pose.yaw,
        pose.pitch,
        bits.has(game::CapBit::CameraRoll) ? pose.roll : 0.0f,
        pose.fov,
        true
    };
}

game::Presentation WorldDriver::pausedPreviewPresentation(
    keyframe::CameraRenderState const& pose, float frozenPartial
) const {
    auto next = mPresentation;
    if (!next.observer.followActive) {
        next.observer                           = {};
        next.visibility.hideSubject             = false;
        next.visibility.firstPersonHandsVisible = true;
        next.camera                             = {game::CameraMode::Override, cameraPose(pose), false};
    } else {
        auto const mode = next.camera.thirdPerson ? game::CameraMode::FollowThirdPerson : game::CameraMode::Override;
        next.camera     = {mode, cameraPose(pose), next.camera.thirdPerson};
    }
    next.environment.partialTickOverride = frozenPartial;
    return next;
}

bool WorldDriver::setObserverPose(keyframe::CameraRenderState const& pose, bool force, bool* overrideCommitted) {
    if (overrideCommitted) *overrideCommitted = false;
    if (shouldInterruptCurrentTick()) return false;
    auto const targetPose = cameraPose(pose);
    auto const targetMode = mExportTimelineActive                                             ? game::CameraMode::ExportDriven
                          : mPresentation.camera.thirdPerson && mPresentation.observer.followActive
                              ? game::CameraMode::FollowThirdPerson
                              : game::CameraMode::Override;
    if (!force && mPresentation.camera.mode == targetMode && sameCameraPose(mPresentation.camera.pose, targetPose)) {
        if (overrideCommitted) *overrideCommitted = true;
        return syncObserver(false, false);
    }
    auto next        = mPresentation;
    next.camera.pose = targetPose;
    next.camera.mode = targetMode;
    bool const committed = commit(std::move(next));
    if (overrideCommitted) *overrideCommitted = committed;
    return committed && syncObserver(force, false);
}

bool WorldDriver::syncObserver(bool force, bool clientTick) {
    auto guard = activeGuard();
    if (guard != mObserverGuard) resetObserver(guard);
    if (guard == game::WorldGuard{} || shouldInterruptCurrentTick()) return false;
    auto& server = mPendingServerTarget;
    finishServerObserver();
    if (clientTick && server.retryTicks) --server.retryTicks;
    auto const& camera = mPresentation.camera.pose;
    if (!camera) return flushServerObserver();
    auto plan = mObserver->planSync(
        {camera->position, camera->yaw, camera->pitch, camera->roll, camera->fov, camera->valid},
        guard.sessionId,
        guard.dimensionId,
        force
    );
    if (plan) {
        auto status = game::okStatus();
        if (plan->correctionResetRequired) status = mHost.camera().resetMovementCorrection(guard);
        if (game::isOk(status)) status = mHost.camera().setObserverFeet(guard, plan->feet, plan->yaw, plan->pitch);
        mObserver->complete(plan->generation, game::isOk(status));
        if (!game::isOk(status) || mLiveSession
            || !mHost.clientSession().capabilityBits().has(game::CapBit::ServerObserverFeet)) {
            report(status);
            return game::isOk(status);
        }
        // A local teleport or snapback can set plan->forced without requesting a server park.
        ServerObserverColumn const column{plan->chunkX, plan->chunkZ};
        bool const sameQueued = server.queued && server.queued->column == column;
        bool const park       = force || (sameQueued && server.queued->explicitForce);
        PendingServerObserverTarget target{guard, column, plan->feet, plan->yaw, plan->pitch, park};
        if (server.inFlight) {
            // Compare against the destination of the outstanding move, even if we returned
            // to the last successful column. A same-column park still needs its own move.
            if (!park && server.inFlight->column == column) {
                server.queued.reset();
                target.explicitForce = server.inFlight->explicitForce;
                server.inFlight = target; // Latest coordinates for a possible retry.
            } else server.queued = target;
            return true;
        }
        if (!sameQueued) server.failures = server.retryTicks = 0;
        if (!column.needsSync(server.lastSucceededColumn, server.lastSucceededGuard == guard, park, server.failures != 0)) {
            server.queued.reset();
            return true;
        }
        server.queued = target;
    }
    return flushServerObserver();
}

void WorldDriver::finishServerObserver() {
    auto& server = mPendingServerTarget;
    if (!server.inFlight) return;
    game::Status result;
    {
        std::scoped_lock lock(server.completion->mutex);
        if (!server.completion->result || server.completion->sequence != server.sequence) return;
        result = std::move(*server.completion->result);
    }
    auto const target = *server.inFlight;
    server.inFlight.reset();
    server.completion.reset();
    if (game::isOk(result)) {
        server.lastSucceededGuard  = target.guard;
        server.lastSucceededColumn = target.column;
        server.failures = server.retryTicks = 0;
    } else if (server.queued && server.queued->column != target.column) {
        // A newer target owns the slot. Never revive the superseded request.
        server.failures = server.retryTicks = 0;
    } else {
        if (!server.queued) server.queued = target;
        server.failures = std::min(server.failures + 1, 5u);
        // Retry once on the next tick, then wait 2, 4, 8 or 16 client ticks.
        server.retryTicks = 1u << (server.failures - 1);
        if (game::errorOf(result)->code != game::ErrorCode::Cancelled && server.failures == 1) report(result);
    }
    mServerMove->store(false);
}

bool WorldDriver::flushServerObserver() {
    auto& server = mPendingServerTarget;
    if (!server.queued || server.inFlight) return false;
    if (server.retryTicks) return true;
    if (mLiveSession || !mHost.clientSession().capabilityBits().has(game::CapBit::ServerObserverFeet)) return false;
    auto const target = *server.queued;
    server.queued.reset();
    server.inFlight = target;
    server.sequence = ++mServerSequence;
    server.completion = std::make_shared<ServerObserverCompletion>();
    mServerMove = std::make_shared<std::atomic_bool>(true);
    // The callback owns only this request's mailbox. The game thread consumes it by sequence.
    auto complete = [slot = server.completion, pending = mServerMove, sequence = server.sequence](game::Status result) {
        std::scoped_lock lock(slot->mutex);
        if (slot->result) return;
        slot->sequence = sequence;
        slot->result   = std::move(result);
        if (game::isOk(*slot->result)) pending->store(false);
    };
    auto ticket = mHost.camera().setServerObserverFeet(
        target.guard, target.feet, target.yaw, target.pitch, complete
    );
    if (auto failure = game::errorOf(ticket)) {
        complete(*failure);
        finishServerObserver();
        return false;
    }
    finishServerObserver(); // Some executors complete inline, including on eviction.
    return true;
}


std::optional<CapturedCameraPose> WorldDriver::captureClientCamera() const {
    auto const guard  = activeGuard();
    auto       result = mHost.camera().readRenderedCamera(guard);
    auto       frame  = std::get_if<game::RenderedCamera>(&result);
    if (!frame) return std::nullopt;
    auto const* pose = frame->sleepingView && !frame->foreignCamera ? &*frame->sleepingView : &frame->pose;

    if (!pose || !pose->valid || !finitePosition(pose->position) || !std::isfinite(pose->yaw)
        || !std::isfinite(pose->pitch) || !std::isfinite(pose->roll) || !(pose->fov > 1.0f && pose->fov < 179.0f))
        return std::nullopt;
    auto const& p = pose->position;
    return CapturedCameraPose{p.x, p.y, p.z, pose->yaw, pose->pitch, pose->roll, pose->fov};
}

model::Vec3 WorldDriver::clipCameraRay(model::Vec3 const& anchor, model::Vec3 const& target) const {
    if (!capabilities().supportsBlockRaycast || shouldInterruptCurrentTick()) return target;
    float const distance = std::hypot(target.x - anchor.x, target.y - anchor.y, target.z - anchor.z);
    if (!std::isfinite(distance) || distance <= 1e-4f) return target;
    auto guard   = activeGuard();
    auto clipped = keyframe::clipCameraBoxDistance(
        anchor,
        target,
        keyframe::CameraWallMargin,
        [&](auto from, auto to) -> std::optional<model::Vec3> {
            auto result = mHost.terrain().pickBlock(guard, from, to);
            auto hit    = std::get_if<game::BlockPickResult>(&result);
            if (hit && hit->hit && finitePosition(hit->hitPos)) return hit->hitPos;
            return std::nullopt;
        }
    );
    return keyframe::clippedCameraPosition(anchor, target, distance, clipped);
}

bool WorldDriver::moveExportObserver(keyframe::CameraRenderState const& pose) {
    if (!mExportTimelineActive) return setObserverPose(pose);
    auto const subject = mExportCameraMode == model::CameraKeyframeMode::Interpolated
                           ? std::nullopt : mStreamer.resolveSubjectRawId(mExportCameraSubject.value_or(""));
    return moveExportObserver(pose, mExportCameraMode, subject);
}

bool WorldDriver::moveExportObserver(
    keyframe::CameraRenderState const& pose, model::CameraKeyframeMode mode, std::optional<int64_t> subjectId
) {
    if (!mExportTimelineActive || shouldInterruptCurrentTick()) return false;
    auto next        = mPresentation;
    next.camera.pose = cameraPose(pose);
    bool const follow = mode != model::CameraKeyframeMode::Interpolated;
    if (!applyFollowPresentation(std::move(next), subjectId, follow, mode == model::CameraKeyframeMode::ThirdPerson))
        return false;
    // The camera is already committed even if the server move is pending or no move was needed.
    syncObserver(false, false);
    return true;
}

void WorldDriver::applyEntityVisibility(model::SceneVisibility const& visibility, uint64_t subjectGeneration) {
    if (shouldInterruptCurrentTick()) return;
    auto const update = mEntityVisibility.computeUpdate(visibility, subjectGeneration, [this](std::string_view key) {
        return mStreamer.resolveSubjectRawId(key);
    });
    if (!update) return;
    auto const guard      = activeGuard();
    auto const bits       = mHost.clientSession().capabilityBits();
    auto       next       = mPresentation;
    next.visibility.scene = visibility;
    next.visibility.scene.normalize();
    next.visibility.scene.hideParticles = update->hideParticles && bits.has(game::CapBit::HideParticles);
    auto& ids                           = next.visibility.hiddenRuntimeIds;
    ids.clear();
    auto roster     = mStreamer.roster();
    auto unresolved = update->hiddenUniqueIds;
    for (auto raw : update->hiddenUniqueIds) {
        if (auto id = runtimeIdFor(roster, raw)) {
            ids.push_back(id);
            unresolved.erase(raw);
        }
    }
    if (!unresolved.empty()) {
        auto actors = mHost.actors().enumerateActors(guard);
        if (game::isOk(actors))
            for (auto const& key : std::get<0>(actors))
                if (key.runtimeId && unresolved.contains(key.uniqueId)) ids.push_back(key.runtimeId);
    }
    std::ranges::sort(ids);
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    if (!commit(std::move(next))) invalidateEntityVisibility();
}
void WorldDriver::clearEntityVisibility() {
    invalidateEntityVisibility();
    // The editor requests a clear every idle frame, even before a replay has opened.
    if (!mLiveSession && !mModSessionActive && !mStreamer.hasActiveStream() && activeGuard() == game::WorldGuard{}
        && mPresentation.visibility.hiddenRuntimeIds.empty() && mPresentation.visibility.scene == model::SceneVisibility{})
        return;
    auto next             = mPresentation;
    next.visibility.scene = {};
    next.visibility.hiddenRuntimeIds.clear();
    commit(std::move(next));
}
bool WorldDriver::setScreenPreview(ActiveScreenPreview const* preview) {
    bool const  active   = preview != nullptr;
    bool const  keepOpen = preview && isContainerScreenOpener(preview->packetId);
    auto const& current  = mPresentation.visibility;
    if (current.screenPreview == active && current.containerKeepOpen == keepOpen) return true;
    auto next                         = mPresentation;
    next.visibility.screenPreview     = active;
    next.visibility.containerKeepOpen = keepOpen;
    return commit(std::move(next));
}


void WorldDriver::invalidateEntityVisibility() noexcept { mEntityVisibility.invalidate(); }

bool WorldDriver::isWaitingForScreenClose() const noexcept {
    return mWaitingForScreenClose.load(std::memory_order_acquire);
}

void WorldDriver::setFollowingRecorder(bool following, bool firstPerson) {
    bool const changed = mFollowingRecorder != following;
    if (!changed && mFollowingRecorderFirstPerson == (following && firstPerson)) return;
    mFollowingRecorder            = following;
    mFollowingRecorderFirstPerson = following && firstPerson;
    publishCompatSnapshot();
    if (!changed) return;
    if (following) {
        mScreenPreviewState.resetTriedOpenTick();
        auto const* wanted = mScreenPreviewState.recordedScreenOpenAt(mCurrentTick);
        if (wanted && !mScreenPreviewState.closing())
            openScreenPreview(*wanted, mHost.clientSession().sessionState(), true);
    } else {
        closeScreenPreview();
        mScreenPreviewState.resetTriedOpenTick();
    }
}

void WorldDriver::syncPreviewAfterSeek() {
    syncLevelSimPause(shouldFreezeLevel());
    enforceReplayWorldTime();
    if (!capabilities().supportsScreenPreview || mScreenPreviewState.activeMatchesLanding(mCurrentTick)) return;
    auto const* wanted = mScreenPreviewState.recordedScreenOpenAt(mCurrentTick);
    mScreenPreviewState.resetTriedOpenTick();
    if (closeScreenPreview() || !wanted || !mFollowingRecorder) return;
    openScreenPreview(*wanted, mHost.clientSession().sessionState(), true);
}

void WorldDriver::resetScreenPreview() {
    if (capabilities().supportsScreenPreview) setScreenPreview(nullptr);
    mScreenPreviewState.reset();
    mWaitingForScreenClose        = false;
    mFollowingRecorder            = false;
    mFollowingRecorderFirstPerson = false;
    mExportInitializing           = false;
}

void WorldDriver::trackScreenPacket(uint16_t packetId, std::string_view payload) {
    bool const seeking = mBulkSeekMode || mInSnapshot || mSeekTargetTick >= 0;
    if (isScreenPreviewCloser(packetId)) {
        std::optional<int> closeId;
        if (packetId == protocol::PacketIds::ContainerClose) {
            auto const close = protocol::parseContainerCloseHeader(payload);
            if (close && close->containerId != -1) closeId = close->containerId;
        }
        if (mScreenPreviewState.recordClose(packetId, closeId, mCurrentTick, seeking)) closeScreenPreview();
        return;
    }
    auto const header = screenHeader(packetId, payload);
    if (!header) {
        notePreviewSkip(mScreenPreviewState, mHost.system(), packetId, mCurrentTick, "skip:invalidHeader");
        return;
    }
    if (packetId == protocol::PacketIds::ContainerOpen && header->containerType == -1) {
        // The player inventory screen is not previewed and must not enter mRecordedScreens or close active ones.
        return;
    }
    auto const tracked = mScreenPreviewState.recordOpen(packetId, header->containerId, mCurrentTick, payload, seeking);
    if (tracked.shouldDispatchTradeRefresh) {
        auto const ticket = mStreamer.injectGamePacket(packetId, payload);
        if (ticket) mStreamer.pumpOnGameThread(activeGuard());
        if (!ticket || !mStreamer.isPacketTicketCompleted(*ticket)) {
            notePreviewSkip(mScreenPreviewState, mHost.system(), packetId, tracked.screen->openTick, "skip:tradeRefresh");
        }
        return;
    }
    if (tracked.shouldReplaceActive) {
        closeScreenPreview();
        mScreenPreviewState.resetTriedOpenTick();
    }
    if (tracked.shouldOpenNow && tracked.screen && !mScreenPreviewState.closing()
        && tracked.screen->openTick != mScreenPreviewState.triedOpenTick()) {
        openScreenPreview(*tracked.screen, mHost.clientSession().sessionState(), false);
    }
}

bool WorldDriver::canOpenScreenPreview(game::SessionState const& top) const {
    if (!mFollowingRecorder || mSeekTargetTick >= 0 || mBulkSeekMode || mInSnapshot || mExportInitializing
        || mScreenPreviewState.closing() || mScreenPreviewState.active() || isSeekDrainPending())
        return false;
    // Ordinary packets can be pumped synchronously before the opener, even during continuous playback.
    bool const ready = !shouldInterruptCurrentTick() && !chunkInjectionHoldsReplay() && mChunks.isSettled()
                    && mPendingPersistentOps.empty() && !observerPending();
    return ready && hasJoinedReplayWorld() && mStreamer.hasActiveStream() && capabilities().supportsScreenPreview
        && top.inWorld && !top.screenOpen && top.scheduledPopCount <= 0 && !isReplayPoppableScreen(top.screenName);
}

void WorldDriver::openScreenPreview(RecordedScreen const& screen, game::SessionState const& top, bool reopen) {
    auto const header = screenHeader(screen.packetId, screen.payload);
    auto const skip = [&](std::string_view action, bool markTried = false) {
        notePreviewSkip(mScreenPreviewState, mHost.system(), screen.packetId, screen.openTick, action, markTried);
    };
    if (!canOpenScreenPreview(top)) {
        if (!mFollowingRecorder) return skip("skip:notFollowing");
        if (mSeekTargetTick >= 0 || mBulkSeekMode || mInSnapshot) return skip("skip:seeking");
        if (mExportInitializing) return skip("skip:exportInit");
        if (isSeekDrainPending()) return skip("skip:drainPending", false);
        bool const ready = !shouldInterruptCurrentTick() && !chunkInjectionHoldsReplay() && mChunks.isSettled()
                        && mPendingPersistentOps.empty() && !observerPending();
        if (!ready) return skip("skip:notSettled", false);
        if (mScreenPreviewState.active()) return skip("skip:alreadyOpen");
        if (mScreenPreviewState.closing() || top.screenOpen || top.scheduledPopCount > 0) return skip("skip:screenBusy");
        return skip("skip:notReady");
    }
    if (!header) return skip("skip:invalidHeader", true);
    if (screen.packetId == protocol::PacketIds::ContainerOpen && header->containerType == -1)
        return skip("skip:inventory", true);
    auto const guard = activeGuard();
    if (guard == game::WorldGuard{}) return skip("skip:noWorld");
    // A preview has no asynchronous owner. Defer it until one synchronous pump can deliver the opener.
    if (mStreamer.drainState().injectionQueuePending) mStreamer.pumpOnGameThread(guard);
    if (mStreamer.drainState().injectionQueuePending) return skip("skip:queuePending");
    ActiveScreenPreview const
        preview{screen.packetId, screen.id, header->containerType, screen.openTick, header->entityUniqueId};
    if (preview.entityRaw != -1 && preview.entityRaw != 0) {
        auto const actors = mHost.actors().enumerateActors(guard);
        if (!game::isOk(actors)) return skip("skip:actorQueryFailed");
        if (!std::ranges::any_of(std::get<0>(actors), [&](auto const& actor) {
                return actor.uniqueId == preview.entityRaw;
            }))
            return skip("skip:entityMissing");
    } else if (screen.packetId == protocol::PacketIds::ContainerOpen
               && containerTypeNeedsBlockEntity(header->containerType)) {
        auto const presence = mHost.terrain().readSubChunkPresence(
            guard, {header->blockX >> 4, header->blockZ >> 4}, static_cast<int8_t>(header->blockY >> 4)
        );
        auto const present = mHost.terrain().hasBlockEntity(guard, header->blockX, header->blockY, header->blockZ);
        auto const pendingLoads = mHost.terrain().hasPendingChunkLoads(guard);
        if (presence.sectionReady == false) return skip("skip:subChunkNotReady", false);
        if (present == false) return skip("skip:blockEntityMissing");
        if (pendingLoads == true
            && mScreenPreviewState.shouldWaitForChunkLoads(screen.openTick, ReplayScreenPreviewState::Clock::now())) {
            return skip("skip:pendingChunkLoads", false);
        }
    }
    if (!setScreenPreview(&preview)) return skip("skip:presentationFailed");
    auto const ticket = mStreamer.injectGamePacket(screen.packetId, screen.payload);
    if (!ticket) {
        setScreenPreview(nullptr);
        return skip("skip:injectFailed");
    }
    mStreamer.pumpOnGameThread(guard);
    if (!mStreamer.isPacketTicketCompleted(*ticket)) {
        setScreenPreview(nullptr);
        return skip("skip:deliveryIncomplete");
    }
    mScreenPreviewState.setActive(preview, ReplayScreenPreviewState::Clock::now());
    if (reopen && isContainerScreenOpener(screen.packetId)) {
        auto const contents = mScreenPreviewState.containerContentsForInterval(screen.openTick, mCurrentTick);
        std::size_t queued = 0;
        for (auto const& packet : contents) {
            if (!mStreamer.injectGamePacket(packet.packetId, packet.payload)) break;
            if (++queued % PacketStreamer::kDefaultMaxNormalBatch == 0) mStreamer.pumpOnGameThread(guard);
        }
        if (queued % PacketStreamer::kDefaultMaxNormalBatch != 0) mStreamer.pumpOnGameThread(guard);
    }
}

bool WorldDriver::closeScreenPreview() {
    if (!mScreenPreviewState.active() && !mScreenPreviewState.closing()) {
        if (mPresentation.visibility.screenPreview) setScreenPreview(nullptr);
        return false;
    }
    return closeScreenPreview(mHost.clientSession().sessionState());
}

bool WorldDriver::closeScreenPreview(game::SessionState const& top) {
    mScreenPreviewState.beginClose();
    setScreenPreview(nullptr);
    auto const& closing = mScreenPreviewState.closing();
    auto const deliver = [&](uint16_t id, std::string_view payload) {
        if (!hasJoinedReplayWorld() || !mStreamer.hasActiveStream()) return false;
        auto const guard = activeGuard();
        // A snapshot or pending seek may discard the stream queue before the next pump.
        if (mInSnapshot || mStreamer.drainState().injectionQueuePending) {
            auto const status = mHost.worldPackets().applyPacket(guard, id, payload);
            report(status);
            return game::isOk(status);
        }
        auto const ticket = mStreamer.injectGamePacket(id, payload);
        if (!ticket) return false;
        mStreamer.pumpOnGameThread(guard);
        return mStreamer.isPacketTicketCompleted(*ticket);
    };
    if (mScreenPreviewState.takeClosePacket()) {
        uint16_t    id = protocol::PacketIds::ClientboundCloseScreen;
        std::string payload;
        if (isContainerScreenOpener(closing->packetId)) {
            id      = protocol::PacketIds::ContainerClose;
            payload = protocol::encodeContainerClose(
                static_cast<int8_t>(closing->id),
                static_cast<int8_t>(closing->type),
                true
            );
        }
        bool const delivered = deliver(id, payload);
        if (!delivered) {
            notePreviewSkip(mScreenPreviewState, mHost.system(), closing->packetId, closing->openTick, "skip:closeFailed");
        }
    }
    if (mScreenPreviewState.takeCloseAck(top)) {
        auto const payload = protocol::encodeContainerClose(
            static_cast<int8_t>(closing->id), static_cast<int8_t>(-9), false
        );
        deliver(protocol::PacketIds::ContainerClose, payload);
    }
    if (mScreenPreviewState.shouldPopClosingScreen(top)) {
        // A synthetic close may already have exposed a user screen. Recheck the owned family natively.
        (void)mHost.clientSession().popTopScreenIfExpected(closing->expectedScreenNames);
    }
    if (!closing) mWaitingForScreenClose = false;
    return mScreenPreviewState.waitingForClose();
}

void WorldDriver::tickScreenPreview() {
    auto const top = mHost.clientSession().sessionState();
    bool const gated = isWaitingForScreenClose();
    auto const& closing = mScreenPreviewState.closing();
    if (closing || gated) {
        if (closing) closeScreenPreview(top);
        auto const& active = mScreenPreviewState.active();
        bool const blocked = gated && mScreenPreviewState.blocksMutation(top);
        // Only this client-tick boundary spends the wait budget and permits another pop.
        bool const expired = mScreenPreviewState.endCloseTick(blocked);
        // The final watch tick can make an ack due even when the native screen never appeared.
        if (expired && closing && isConfirmedIdleHud(top)) closeScreenPreview(top);
        mWaitingForScreenClose = gated && !expired && (closing || blocked);
        if (closing || (gated && !active)) return;
    } else if (mScreenPreviewState.closeWaitTicks() && !mScreenPreviewState.blocksMutation(top)) {
        mScreenPreviewState.resetCloseWaitTicks();
    }
    if (!mScreenPreviewState.active()) {
        if (mPresentation.visibility.screenPreview && !setScreenPreview(nullptr)) return;
        if (!canOpenScreenPreview(top)) return;
        auto const* wanted = mScreenPreviewState.recordedScreenOpenAt(mCurrentTick);
        if (wanted && wanted->openTick != mScreenPreviewState.triedOpenTick()) openScreenPreview(*wanted, top, true);
        return;
    }
    if (!mFollowingRecorder || shouldInterruptCurrentTick()) {
        closeScreenPreview(top);
        return;
    }
    bool const seeking = mSeekTargetTick >= 0 || mBulkSeekMode || mInSnapshot || mSeekDrainActive;
    auto const transition = mScreenPreviewState.advanceActive(top, seeking, ReplayScreenPreviewState::Clock::now());
    if (transition == PreviewTransition::TimedOut) {
        closeScreenPreview(top);
    } else if (transition == PreviewTransition::Dismissed) {
        setScreenPreview(nullptr);
    }
}

} // namespace playback::core::replay
