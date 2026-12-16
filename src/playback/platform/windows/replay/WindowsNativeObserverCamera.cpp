// The 26.20 SDK's IOptionRegistry is a stub. Select the complete interface before including client headers.
#if __has_include("mc/client/options/IOptions.h")
#include "mc/client/options/IOptions.h"
#elif __has_include("mc/world/effect/MobEffectIds.h")
#include "mc/client/options/IOptionRegistry.h"
#else
#include "mc-external/IOptionRegistry.h"
#endif

#include "playback/platform/windows/replay/WindowsNativeObserverCamera.h"

#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/ThirdPersonPullBack.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "playback/platform/windows/replay/WindowsReplayContext.h"
#include "playback/visuals/ClientCameraCapture.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayHudHooks.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/vanilla_components/StateVectorComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/DynamicRenderOffsetComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/MovementWasCorrectedComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/RenderRotationComponent.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/MovePlayerPacket.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/phys/HitResult.h"
#include "mc/world/phys/HitResultType.h"

#include <cmath>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

namespace playback::platform::windows::replay {
namespace {

bool canPlaceObserver(WindowsReplayContext const& context, keyframe::CameraRenderState const& pose) {
    return context.joined.load(std::memory_order_acquire)
        && !context.dimensionTransitionPending.load(std::memory_order_acquire)
        && !context.cleanupPending.load(std::memory_order_acquire) && std::isfinite(pose.x) && std::isfinite(pose.y)
        && std::isfinite(pose.z) && std::isfinite(pose.pitch) && std::isfinite(pose.yaw);
}

template <class PacketT>
void setTeleportData(PacketT& move) {
    if constexpr (requires { move.mTeleportData; }) {
        using Data         = typename std::remove_cvref_t<decltype(*move.mTeleportData)>::value_type;
        move.mTeleportData = Data{0, -1};
    }
}

integration::CompatTrackCameraMode compatMode(state::editing::model::CameraKeyframeMode mode) {
    using state::editing::model::CameraKeyframeMode;
    switch (mode) {
    case CameraKeyframeMode::FirstPerson:
        return integration::CompatTrackCameraMode::FirstPerson;
    case CameraKeyframeMode::ThirdPerson:
        return integration::CompatTrackCameraMode::ThirdPerson;
    default:
        return integration::CompatTrackCameraMode::Interpolated;
    }
}

} // namespace

WindowsNativeObserverCamera::WindowsNativeObserverCamera(
    WindowsReplayContext& context,
    std::function<void()> tickWeatherCallback
)
: mContext(context),
  mTickWeatherCallback(std::move(tickWeatherCallback)) {}

std::optional<ports::CapturedCameraPose> WindowsNativeObserverCamera::captureClientCamera() const {
    auto const pose = visuals::captureClientCamera();
    if (!pose) return std::nullopt;
    return ports::CapturedCameraPose{pose->x, pose->y, pose->z, pose->yaw, pose->pitch, pose->roll, pose->fov};
}

void WindowsNativeObserverCamera::pinCameraForRender(keyframe::CameraRenderState const& pose) {
    if (!canPlaceObserver(mContext, pose)) return;
    Player* player;
    {
        std::scoped_lock lock(mContext.stateMutex);
        player = mContext.replayPlayer;
    }
    if (!player) return;

    // The client player and MovePlayer use eye coordinates. Only server sync subtracts the 1.62f eye height.
    ::Vec3 const position{pose.x, pose.y, pose.z};
    ::Vec2 const rotation{pose.pitch, pose.yaw};
    auto&        components                       = player->mBuiltInComponents;
    components->mStateVectorComponent->mPos       = position;
    components->mStateVectorComponent->mPosPrev   = position;
    components->mStateVectorComponent->mPosDelta  = ::Vec3{};
    components->mActorRotationComponent->mRot     = rotation;
    components->mActorRotationComponent->mRotPrev = rotation;

    auto& entity = player->getEntityContext();
    if (auto pos = entity.tryGetComponent<RenderPositionComponent>()) pos->mValue = position;
    if (auto rot = entity.tryGetComponent<RenderRotationComponent>()) rot->mRot = rotation;
    visuals::syncReplayEntityBoundingBox(*player, {pose.x, pose.y, pose.z});
    entity.removeComponent<MovementWasCorrectedComponent>();
    if (auto offset = entity.tryGetComponent<DynamicRenderOffsetComponent>()) {
        offset->mCurrentOffset      = ::Vec3{};
        offset->mNormalizedOffset   = ::Vec3{};
        offset->mPreviousOffset     = ::Vec3{};
        offset->mInterpolationSpeed = 0.0f;
        offset->mCurrentPosDelta    = ::Vec3{};
    }
    if (auto* walk = game::compat::walkAnimationComponent(*player)) {
        walk->mWalkAnimSpeedO   = 0.0f;
        walk->mWalkAnimSpeed    = 0.0f;
        walk->mWalkAnimPos      = 0.0f;
        walk->mMovementThisTick = 0.0f;
    }
    if (auto interp = entity.tryGetComponent<MovementInterpolatorComponent>()) {
        *interp->mPos          = position;
        *interp->mRot          = rotation;
        interp->mHeadYaw       = pose.yaw;
        interp->mPositionSteps = 0;
        interp->mRotationSteps = 0;
        interp->mHeadYawSteps  = 0;
    }
}

void WindowsNativeObserverCamera::setObserverPose(keyframe::CameraRenderState const& pose) {
    if (!canPlaceObserver(mContext, pose)) return;
    {
        std::scoped_lock lock(mContext.stateMutex);
        if (!mContext.replayPlayer || !mContext.networkHandler) return;
    }
    setPerspective(Perspective::FirstPerson);
    teleportReplayPlayer(pose);
    pinCameraForRender(pose);
    ChunkPos const chunk{pose.x, pose.z};
    if (!mLastObserverServerSyncChunk || mLastObserverServerSyncChunk->x != chunk.x
        || mLastObserverServerSyncChunk->z != chunk.z) {
        syncObserverServerPosition(pose);
    }
}

void WindowsNativeObserverCamera::parkObserverAtPose(keyframe::CameraRenderState const& pose) {
    // On release the server needs the precise final position, even within the last preview chunk.
    mLastObserverServerSyncChunk.reset();
    setObserverPose(pose);
}

void WindowsNativeObserverCamera::teleportReplayPlayer(keyframe::CameraRenderState const& pose) {
    if (!canPlaceObserver(mContext, pose)) return;
    Player*                     player;
    LegacyClientNetworkHandler* handler;
    {
        std::scoped_lock lock(mContext.stateMutex);
        player  = mContext.replayPlayer;
        handler = mContext.networkHandler;
    }
    if (!player || !handler) return;
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
    if (!packet || !packet->mHandler) return;
    auto& move          = static_cast<MovePlayerPacket&>(*packet);
    move.mPlayerID      = player->getRuntimeID();
    move.mPos           = ::Vec3{pose.x, pose.y, pose.z};
    move.mRot           = ::Vec2{pose.pitch, pose.yaw};
    move.mYHeadRot      = pose.yaw;
    move.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
    setTeleportData(move);
    move.mOnGround = false;
    WindowsReplayContext::InjectionGuard guard(mContext, packet.get());
    packet->mHandler->handle(handler->mServerGuid.get(), *handler, packet);
    mObserverServerPositionDirty = true;
}

WindowsNativeObserverCamera::Perspective WindowsNativeObserverCamera::perspective() const {
    auto client = game::clientInstance();
    if (!client) return Perspective::FirstPerson;
    switch (client->getOptions().getPlayerViewPerspective()) {
    case 1:
        return Perspective::ThirdPersonBack;
    case 2:
        return Perspective::ThirdPersonFront;
    default:
        return Perspective::FirstPerson;
    }
}

void WindowsNativeObserverCamera::setPerspective(Perspective perspective) {
    auto client = game::clientInstance();
    if (!client) return;
    auto&     options = client->getOptions();
    int const value   = static_cast<int>(perspective);
    if (options.getPlayerViewPerspective() != value) options.setPlayerViewPerspective(value);
}

bool WindowsNativeObserverCamera::isOnClientThread() const noexcept {
    auto const owner = mClientThreadId.load(std::memory_order_acquire);
    return owner != std::thread::id{} && owner == std::this_thread::get_id();
}

state::editing::model::Vec3 WindowsNativeObserverCamera::clipCameraRay(
    state::editing::model::Vec3 const& anchor,
    state::editing::model::Vec3 const& target
) const {
    if (!isOnClientThread()) return target;
    if (!mContext.joined.load(std::memory_order_acquire)
        || mContext.dimensionTransitionPending.load(std::memory_order_acquire)
        || mContext.cleanupPending.load(std::memory_order_acquire)) {
        return target;
    }
    Player* player;
    {
        std::scoped_lock lock(mContext.stateMutex);
        player = mContext.replayPlayer;
    }
    if (!player) return target;
    float const dx       = target.x - anchor.x;
    float const dy       = target.y - anchor.y;
    float const dz       = target.z - anchor.z;
    float const distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(distance) || distance <= 1e-4f
        || distance >= static_cast<float>(std::numeric_limits<int>::max()))
        return target;
    auto&      source  = player->getDimensionBlockSource();
    int const  maxDist = static_cast<int>(std::ceil(distance)) + 1;
    auto const castRay = [&](auto const& from, auto const& to) -> std::optional<keyframe::ThirdPersonClipHit> {
        auto const hit = source.clip(
            ::Vec3{from.x, from.y, from.z},
            ::Vec3{to.x, to.y, to.z},
            false,
            ShapeType::CollisionForCamera,
            maxDist,
            false,
            false,
            nullptr,
            [](BlockSource const&, Block const&, bool) { return true; },
            false
        );
        if (hit.mType != HitResultType::Tile) return std::nullopt;
        return keyframe::ThirdPersonClipHit{hit.mPos.x, hit.mPos.y, hit.mPos.z};
    };
    auto const clipped = keyframe::clipCameraBoxDistance(anchor, target, keyframe::CameraWallMargin, castRay);
    return keyframe::clippedCameraPosition(anchor, target, distance, clipped);
}

void WindowsNativeObserverCamera::setSolidSky(bool enabled, uint32_t color) {
    visuals::setReplaySolidSky(enabled, color);
}

void WindowsNativeObserverCamera::setHideParticles(bool hidden) {
    // EntityView publishes the complete filter first. Do not replace it with a particle-only snapshot.
    if (!visuals::isReplayHudContextActive() || visuals::areReplayParticlesHidden() == hidden) return;
    visuals::EntityVisibilitySnapshot snapshot{};
    snapshot.hideParticles = hidden;
    visuals::setEntityVisibility(std::move(snapshot));
}

void WindowsNativeObserverCamera::setCameraRoll(float degrees) {
    if (!std::isfinite(degrees)) return;
    std::scoped_lock lock(mContext.stateMutex);
    auto&            camera = mContext.observerRenderState.evaluatedCamera;
    if (camera) camera->roll = degrees;
}

void WindowsNativeObserverCamera::publishCompatSnapshot(integration::CompatSessionSnapshot const& snapshot) const {
    if (!snapshot.replayActive) {
        integration::clearCompatSessionSnapshot();
        return;
    }
    auto published = snapshot;
    if (auto const render = keyframe::currentCameraTimelineRenderContext();
        render && render->source == keyframe::CameraTimelineSource::Export) {
        auto const mode =
            render->sample ? compatMode(render->sample->mode) : integration::CompatTrackCameraMode::Interpolated;
        published.firstPersonFollow = mode == integration::CompatTrackCameraMode::FirstPerson;
        published.thirdPersonFollow = mode == integration::CompatTrackCameraMode::ThirdPerson;
    } else if (mContext.exportTimelineActive.load(std::memory_order_acquire)) {
        std::scoped_lock lock(mCompatShotMutex);
        if (mExportCompatShot) {
            published.firstPersonFollow = mExportCompatShot->mode == integration::CompatTrackCameraMode::FirstPerson;
            published.thirdPersonFollow = mExportCompatShot->mode == integration::CompatTrackCameraMode::ThirdPerson;
        }
    }
    published.firstPersonModHudVisible = published.firstPersonFollow && visuals::shouldShowFirstPersonModHud();
    published.wholeHudHidden           = snapshot.wholeHudHidden || visuals::isWholeHudHiddenNow();
    if (isOnClientThread() && mContext.joined.load(std::memory_order_acquire)
        && !mContext.dimensionTransitionPending.load(std::memory_order_acquire)) {
        Player*                      player;
        std::optional<ActorUniqueID> recorded;
        std::optional<int64_t>       followed;
        {
            std::scoped_lock lock(mContext.stateMutex);
            player   = mContext.replayPlayer;
            recorded = mContext.recordedLocalPlayerId;
            followed = mContext.observerRenderState.effectiveSubjectId;
        }
        if (player && recorded) {
            if (auto* actor = player->getLevel().fetchEntity(*recorded, false)) {
                published.recordedPlayerRuntimeId = static_cast<uint64_t>(actor->getRuntimeID().rawID);
            }
        }
        if (player && followed && (published.firstPersonFollow || published.thirdPersonFollow)) {
            if (auto* actor = player->getLevel().fetchEntity(ActorUniqueID{*followed}, false)) {
                published.followedActorRuntimeId = static_cast<uint64_t>(actor->getRuntimeID().rawID);
            }
        }
    }
    integration::publishCompatSessionSnapshot(published);
}

void WindowsNativeObserverCamera::applyLocalCameraOffset(ports::ReplayCameraOffsetEvent const& event) {
    std::optional<visuals::EntityRenderPose> view;
    if (event.hasView) {
        view = visuals::EntityRenderPose{
            {event.viewX, event.viewY, event.viewZ},
            event.viewPitch,
            event.viewYaw,
            event.viewYaw,
            event.viewYaw
        };
    }
    visuals::queueReplaySubjectCameraOffset({event.offsetX, event.offsetY, event.offsetZ}, event.fov, view);
}

void WindowsNativeObserverCamera::onPlaybackSpeedChanged(float speed) { mPlaybackSpeed = speed; }

void WindowsNativeObserverCamera::onExportCompatCameraChanged(
    state::editing::model::CameraKeyframeMode mode,
    std::optional<std::string_view>           subject
) {
    integration::CompatTrackCameraShot shot{
        compatMode(mode),
        subject ? std::optional<std::string>(*subject) : std::nullopt,
    };
    std::scoped_lock lock(mCompatShotMutex);
    mExportCompatShot = std::move(shot);
}

void WindowsNativeObserverCamera::tickWeatherRendererIfNeeded() {
    if (mTickWeatherCallback) mTickWeatherCallback();
}

} // namespace playback::platform::windows::replay
