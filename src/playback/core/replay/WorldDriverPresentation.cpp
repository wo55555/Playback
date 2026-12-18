#include "playback/core/replay/WorldDriver.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/game/Client.h"
#include "playback/game/View.h"
#include "playback/game/World.h"
#include "playback/ports/PacketCodec.h"

#include <algorithm>
#include <cmath>

namespace playback::core::replay {
namespace {

bool finitePosition(model::Vec3 const& p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }

bool unavailable(game::Status const& status) {
    auto const* error = game::errorOf(status);
    return error && error->code == game::ErrorCode::Unavailable;
}

uint64_t runtimeIdFor(ReplayEntityRoster const& roster, int64_t id) {
    return id == protocol::kRecordedPlayerUniqueId ? protocol::kRecordedPlayerRuntimeId
                                                   : roster.resolveRuntimeId(id).value_or(0);
}

std::optional<ports::ContainerOpenHeader> screenHeader(uint16_t packetId, std::string_view payload) {
    using namespace protocol::PacketIds;
    if (packetId == ContainerOpen) {
        auto const open = ports::packetCodec().parseContainerOpenHeader(payload);
        if (!open || open->containerType == -1) return std::nullopt;
        return open;
    }
    ports::ContainerOpenHeader header{};
    header.containerType = -1;
    if (packetId == UpdateTrade) {
        auto const trade = ports::packetCodec().parseUpdateTradeHeader(payload);
        if (!trade) return std::nullopt;
        header.containerId    = trade->containerId;
        header.containerType  = trade->containerType;
        header.entityUniqueId = trade->entityUniqueId;
    } else if (packetId == UpdateEquip) {
        auto const equip = ports::packetCodec().parseUpdateEquipHeader(payload);
        if (!equip) return std::nullopt;
        header.containerId    = equip->containerId;
        header.containerType  = equip->containerType;
        header.entityUniqueId = equip->entityUniqueId;
    } else if (packetId != ShowModalForm) return std::nullopt;
    return header;
}

} // namespace

LivePoseSample WorldDriver::readLivePose() const {
    auto const  result = game::view::liveCameraPose(mContext, activeGuard());
    auto const* pose   = std::get_if<game::CameraPose>(&result);
    if (!pose || !pose->valid) return {};
    auto const&    p = pose->position;
    LivePoseSample sample{p.x, p.y, p.z, pose->yaw, pose->pitch, pose->fov, true};
    sample.hasPosition = finitePosition(p);
    sample.hasRotation = std::isfinite(pose->yaw) && std::isfinite(pose->pitch);
    sample.hasFov      = pose->fov > 1.0f && pose->fov < 179.0f;
    sample.valid       = sample.hasPosition && sample.hasRotation;
    return sample;
}

void WorldDriver::clearCameraOverride() { report(game::view::clearCameraOverride(mContext, activeGuard())); }

void WorldDriver::setThirdPerson(bool enabled) {
    report(game::view::setThirdPerson(mContext, activeGuard(), enabled));
    if (mNativeFollow) {
        syncNativeFollowPresentation(
            mNativeFollow->subjectActorId,
            mNativeFollow->followActive,
            mNativeFollow->followingRecorder,
            enabled
        );
    }
}

void WorldDriver::setHudHidden(bool hidden) {
    if (mHudHidden == hidden) return;
    auto const status = game::view::setForceHideHud(mContext, hidden);
    if (!game::isOk(status)) return report(status);
    mHudHidden = hidden;
    publishCompatSnapshot();
}

void WorldDriver::syncNativeFollowPresentation(
    std::optional<int64_t> subjectId,
    bool                   followActive,
    bool                   followingRecorder,
    bool                   thirdPerson
) {
    if (mNativeFollow && mNativeFollow->subjectActorId == subjectId && mNativeFollow->followActive == followActive
        && mNativeFollow->followingRecorder == followingRecorder && mNativeFollow->thirdPerson == thirdPerson)
        return;
    game::FollowPresentationState const next{subjectId, followActive, followingRecorder, thirdPerson};
    auto const                          guard  = activeGuard();
    auto const                          status = game::view::setFollowPresentation(mContext, guard, next);
    if (unavailable(status)) {
        // Some providers share the subject mask with scene visibility. Reapply the scene after switching subjects.
        if (game::client::capabilitySnapshot(mContext).subjectHidden.available) {
            auto const roster = mStreamer.roster();
            auto const oldId =
                mNativeFollow && mNativeFollow->followActive ? mNativeFollow->subjectActorId : std::nullopt;
            auto const newId = followActive ? subjectId : std::nullopt;
            if (oldId && oldId != newId) {
                if (auto const id = runtimeIdFor(roster, *oldId))
                    report(game::view::setSubjectHidden(mContext, guard, id, false));
            }
            if (newId) {
                auto const policy = evaluateFollowSubjectPolicy(followActive, thirdPerson);
                if (auto const id = runtimeIdFor(roster, *newId))
                    report(game::view::setSubjectHidden(mContext, guard, id, policy.hideSubject));
            }
            invalidateEntityVisibility();
        }
    } else if (!game::isOk(status)) return report(status);
    mNativeFollow = next;
    publishCompatSnapshot();
}

void WorldDriver::resetNativeFollowPresentation() {
    if (!mNativeFollow) return;
    syncNativeFollowPresentation(std::nullopt, false, false, false);
    mNativeFollow.reset();
}

std::optional<keyframe::CameraRenderState>
WorldDriver::sampleNativeEntityAnchorFallback(ReplaySampleTime const& time, int64_t actorId) const {
    if (!time.isValid() || shouldInterruptCurrentTick()) return std::nullopt;
    auto const guard  = activeGuard();
    auto const actors = game::world::enumerateLiveActors(mContext, guard);
    if (!game::isOk(actors)) return std::nullopt;
    for (auto const& actor : std::get<0>(actors)) {
        if (actor.dimensionId != guard.dimensionId || actor.uniqueId != actorId) continue;
        auto const& p = actor.position;
        if (!finitePosition(p) || !std::isfinite(actor.yaw) || !std::isfinite(actor.pitch)) return std::nullopt;
        keyframe::CameraRenderState pose{p.x, p.y, p.z, actor.yaw, actor.pitch};
        if (actorId != protocol::kRecordedPlayerUniqueId) return pose;
        if (mLocalCameraOffset) {
            auto const& offset = *mLocalCameraOffset;
            if (offset.hasView) {
                pose = {offset.viewX, offset.viewY, offset.viewZ, offset.viewYaw, offset.viewPitch};
            } else {
                pose.x += offset.offsetX;
                pose.y += offset.offsetY;
                pose.z += offset.offsetZ;
            }
            if (offset.fov > 1.0f && offset.fov < 179.0f) pose.fov = offset.fov;
        }
        if (!mLocalViewSamples.empty() && time.requiredAppliedTick() == mCurrentTick) {
            auto const t   = time.partialTick();
            auto const end = mLocalViewSamples.end();
            auto const it  = std::ranges::lower_bound(mLocalViewSamples, t, {}, &ReplayLocalViewSample::fraction);
            if (it == mLocalViewSamples.begin()) {
                pose.yaw   = it->yaw;
                pose.pitch = it->pitch;
            } else {
                auto const& from   = *(it - 1);
                auto const  to     = it == end ? ReplayLocalViewSample{1.0f, pose.pitch, pose.yaw} : *it;
                float const amount = (t - from.fraction) / (to.fraction - from.fraction);
                pose.yaw           = from.yaw + amount * std::remainder(to.yaw - from.yaw, 360.0f);
                pose.pitch         = std::lerp(from.pitch, to.pitch, amount);
            }
        }
        if (!finitePosition({pose.x, pose.y, pose.z}) || !std::isfinite(pose.yaw) || !std::isfinite(pose.pitch))
            return std::nullopt;
        return pose;
    }
    return std::nullopt;
}

void WorldDriver::onLocalViewSamples(std::span<ReplayLocalViewSample const> samples) {
    mLocalViewSamples.assign(samples.begin(), samples.end());
    std::erase_if(mLocalViewSamples, [](auto const& sample) {
        return !(sample.fraction > 0.0f && sample.fraction < 1.0f) || !std::isfinite(sample.yaw)
            || !std::isfinite(sample.pitch);
    });
    std::ranges::stable_sort(mLocalViewSamples, {}, &ReplayLocalViewSample::fraction);
    auto const tail = std::ranges::unique(mLocalViewSamples, {}, &ReplayLocalViewSample::fraction);
    mLocalViewSamples.erase(tail.begin(), tail.end());
}

void WorldDriver::onLocalCameraOffset(ReplayCameraOffsetEvent const& event) { mLocalCameraOffset = event; }

void WorldDriver::onExportCompatCameraChanged(model::CameraKeyframeMode mode, std::optional<std::string_view> subject) {
    mExportCameraMode = mode;
    if (subject) mExportCameraSubject.emplace(*subject);
    else mExportCameraSubject.reset();
    publishCompatSnapshot();
}

void WorldDriver::setObserverPose(keyframe::CameraRenderState const& pose) {
    if (shouldInterruptCurrentTick()) return;
    auto const             guard = activeGuard();
    auto const             caps  = game::client::capabilitySnapshot(mContext);
    game::CameraPose const camera{
        {pose.x, pose.y, pose.z},
        pose.yaw,
        pose.pitch,
        caps.cameraRoll.available ? pose.roll : 0.0f,
        pose.fov,
        true
    };
    if (caps.observerPose.available) {
        auto const status = game::view::setObserverPosition(mContext, guard, camera);
        if (!game::isOk(status) && !unavailable(status)) return report(status);
        if (game::isOk(status) && !caps.cameraRoll.available) return;
    }
    report(game::view::setCameraOverride(mContext, guard, camera));
}

std::optional<ports::CapturedCameraPose> WorldDriver::captureClientCamera() const {
    auto const  guard  = activeGuard();
    auto const  result = game::view::captureClientCamera(mContext, guard);
    auto const* pose   = std::get_if<game::CameraPose>(&result);
    if (!pose || !pose->valid || !finitePosition(pose->position) || !std::isfinite(pose->yaw)
        || !std::isfinite(pose->pitch) || !std::isfinite(pose->roll) || !(pose->fov > 1.0f && pose->fov < 179.0f))
        return std::nullopt;
    auto const& p = pose->position;
    return ports::CapturedCameraPose{p.x, p.y, p.z, pose->yaw, pose->pitch, pose->roll, pose->fov};
}

model::Vec3 WorldDriver::clipCameraRay(model::Vec3 const& anchor, model::Vec3 const& target) const {
    if (!capabilities().supportsBlockRaycast || shouldInterruptCurrentTick()) return target;
    float const distance = std::hypot(target.x - anchor.x, target.y - anchor.y, target.z - anchor.z);
    if (!std::isfinite(distance) || distance <= 1e-4f) return target;
    auto const  result = game::view::clipCameraRay(mContext, activeGuard(), anchor, target);
    auto const* hit    = std::get_if<model::Vec3>(&result);
    return hit && finitePosition(*hit) ? *hit : target;
}

void WorldDriver::moveExportObserver(keyframe::CameraRenderState const& pose) { setObserverPose(pose); }

void WorldDriver::applyEntityVisibility(model::SceneVisibility const& visibility, uint64_t subjectGeneration) {
    if (shouldInterruptCurrentTick()) return;
    auto const update = mEntityVisibility.computeUpdate(visibility, subjectGeneration, [this](std::string_view key) {
        return mStreamer.resolveSubjectRawId(key);
    });
    if (!update) return;
    auto const guard = activeGuard();
    auto const caps  = game::client::capabilitySnapshot(mContext);
    auto const check = [this](game::Status const& status) {
        if (game::isOk(status)) return;
        invalidateEntityVisibility();
        report(status);
    };
    // Resolve recorded UUIDs against the stream before handing the provider a sorted set of current actor IDs.
    auto resolved = visibility;
    resolved.hiddenEntities.clear();
    for (auto const raw : update->hiddenUniqueIds) resolved.hiddenEntities.push_back(makeEntityChoice(raw));
    resolved.normalize();
    auto const scene = game::view::setSceneVisibility(mContext, guard, resolved);
    if (unavailable(scene)) {
        check(game::view::clearEntityVisibility(mContext));
        auto const roster     = mStreamer.roster();
        auto       unresolved = update->hiddenUniqueIds;
        for (auto const raw : update->hiddenUniqueIds) {
            if (auto const id = runtimeIdFor(roster, raw)) {
                check(game::view::setEntityVisibility(mContext, guard, id, false));
                unresolved.erase(raw);
            }
        }
        if (update->hidePlayers || !unresolved.empty()) {
            auto const actors = game::world::enumerateLiveActors(mContext, guard);
            if (game::isOk(actors)) {
                for (auto const& actor : std::get<0>(actors)) {
                    if (actor.dimensionId != guard.dimensionId || !actor.runtimeId) continue;
                    if (unresolved.contains(actor.uniqueId)
                        || (actor.isPlayer && update->hidePlayers && !update->hiddenUniqueIds.contains(actor.uniqueId)))
                        check(game::view::setEntityVisibility(mContext, guard, actor.runtimeId, false));
                }
            }
        }
        if (caps.subjectHidden.available && mNativeFollow && mNativeFollow->followActive && !mNativeFollow->thirdPerson
            && mNativeFollow->subjectActorId) {
            if (auto const id = runtimeIdFor(roster, *mNativeFollow->subjectActorId))
                check(game::view::setSubjectHidden(mContext, guard, id, true));
        }
    } else check(scene);
    mHideParticles = update->hideParticles && caps.hideParticles.available;
    if (caps.hideParticles.available) check(game::view::setParticlesHidden(mContext, guard, mHideParticles));
}

void WorldDriver::clearEntityVisibility() {
    invalidateEntityVisibility();
    report(game::view::clearEntityVisibility(mContext));
    if (mHideParticles) report(game::view::setParticlesHidden(mContext, activeGuard(), false));
    mHideParticles = false;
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
        if (auto const* wanted = mScreenPreviewState.recordedScreenOpenAt(mCurrentTick)) openScreenPreview(*wanted);
    } else {
        if (mScreenPreviewState.active()) closeScreenPreview();
        mScreenPreviewState.resetTriedOpenTick();
    }
}

void WorldDriver::syncPreviewAfterSeek() {
    syncLevelSimPause(shouldFreezeLevel());
    enforceReplayWorldTime();
    if (!capabilities().supportsScreenPreview || mScreenPreviewState.activeMatchesLanding(mCurrentTick)) return;
    auto const* wanted = mScreenPreviewState.recordedScreenOpenAt(mCurrentTick);
    if (mScreenPreviewState.active() || !wanted) closeScreenPreview();
    mScreenPreviewState.resetTriedOpenTick();
    if (wanted) openScreenPreview(*wanted);
}

void WorldDriver::resetScreenPreview() {
    if (capabilities().supportsScreenPreview) report(game::view::setScreenPreviewActive(mContext, false));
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
            auto const close = ports::packetCodec().parseContainerCloseHeader(payload);
            if (close && close->containerId != -1) closeId = close->containerId;
        }
        if (mScreenPreviewState.recordClose(packetId, closeId, mCurrentTick, seeking)) closeScreenPreview();
        return;
    }
    auto const header = screenHeader(packetId, payload);
    if (!header) return;
    auto const tracked = mScreenPreviewState.recordOpen(packetId, header->containerId, mCurrentTick, payload, seeking);
    if (tracked.shouldDispatchTradeRefresh) {
        if (mStreamer.injectGamePacket(packetId, payload)) mStreamer.pumpOnGameThread(activeGuard());
        return;
    }
    if (tracked.shouldReplaceActive) closeScreenPreview();
    if (tracked.shouldOpenNow && tracked.screen) openScreenPreview(*tracked.screen);
}

bool WorldDriver::canOpenScreenPreview() const {
    return mFollowingRecorder && mSeekTargetTick < 0 && !mBulkSeekMode && !mInSnapshot && !mExportInitializing
        && !isWaitingForScreenClose() && !mScreenPreviewState.active() && !shouldInterruptCurrentTick()
        && hasJoinedReplayWorld() && mStreamer.hasActiveStream() && capabilities().supportsScreenPreview
        && game::client::sessionState(mContext).inWorld && !game::view::queryScreenState(mContext).open;
}

void WorldDriver::openScreenPreview(RecordedScreen const& screen) {
    if (!canOpenScreenPreview()) return;
    auto const header = screenHeader(screen.packetId, screen.payload);
    if (!header) return;
    auto const guard = activeGuard();
    if (guard == game::WorldGuard{}) return;
    // A preview has no asynchronous owner. Defer it until one synchronous pump can deliver the opener.
    if (mStreamer.drainState().injectionQueuePending) mStreamer.pumpOnGameThread(guard);
    if (mStreamer.drainState().injectionQueuePending) return;
    ActiveScreenPreview const
        preview{screen.packetId, screen.id, header->containerType, screen.openTick, header->entityUniqueId};
    if (preview.entityRaw != -1 && preview.entityRaw != 0) {
        auto const actors = game::world::enumerateLiveActors(mContext, guard);
        if (!game::isOk(actors) || !std::ranges::any_of(std::get<0>(actors), [&](auto const& actor) {
                return actor.dimensionId == guard.dimensionId && actor.uniqueId == preview.entityRaw;
            }))
            return;
    }
    auto const ticket = mStreamer.injectGamePacket(screen.packetId, screen.payload);
    if (!ticket) return;
    mStreamer.pumpOnGameThread(guard);
    if (!mStreamer.isPacketTicketCompleted(*ticket)) return;
    mScreenPreviewState.setActive(preview);
    auto const status = game::view::setScreenPreviewActive(mContext, true);
    if (!game::isOk(status)) {
        report(status);
        closeScreenPreview();
    }
}

bool WorldDriver::closeScreenPreview() {
    auto const top = game::view::queryScreenState(mContext);
    if (auto const active = mScreenPreviewState.active()) {
        mScreenPreviewState.clearActive();
        report(game::view::setScreenPreviewActive(mContext, false));
        uint16_t    id = protocol::PacketIds::ClientboundCloseScreen;
        std::string payload;
        if (isContainerScreenOpener(active->packetId)) {
            id      = protocol::PacketIds::ContainerClose;
            payload = ports::packetCodec().encodeContainerClose(
                static_cast<int8_t>(active->id),
                static_cast<int8_t>(active->type),
                true
            );
        }
        if (hasJoinedReplayWorld() && mStreamer.hasActiveStream()) {
            auto const guard = activeGuard();
            // A snapshot or pending seek may discard the stream queue before the next pump.
            if (mInSnapshot || mStreamer.drainState().injectionQueuePending) {
                report(
                    game::client::sendPacketToClient(
                        mContext,
                        guard,
                        id,
                        reinterpret_cast<uint8_t const*>(payload.data()),
                        payload.size()
                    )
                );
            } else if (mStreamer.injectGamePacket(id, payload)) mStreamer.pumpOnGameThread(guard);
        }
    } else if (top.isReplayPreview) report(game::view::setScreenPreviewActive(mContext, false));
    return top.isReplayPreview || (top.open && isReplayPoppableScreen(top.screenName));
}

void WorldDriver::tickScreenPreview() {
    if (!mScreenPreviewState.active()) {
        if (!canOpenScreenPreview()) return;
        auto const* wanted = mScreenPreviewState.recordedScreenOpenAt(mCurrentTick);
        if (wanted && wanted->openTick != mScreenPreviewState.triedOpenTick()) openScreenPreview(*wanted);
        return;
    }
    if (!mFollowingRecorder || shouldInterruptCurrentTick()) {
        closeScreenPreview();
    } else if (mScreenPreviewState.incrementPreviewTicks() >= ReplayScreenPreviewState::kNativeCloseCheckMinTicks
               && !game::view::queryScreenState(mContext).open) {
        report(game::view::setScreenPreviewActive(mContext, false));
        mScreenPreviewState.clearActive();
    }
}

} // namespace playback::core::replay
