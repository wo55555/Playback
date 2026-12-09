#include "ReplaySessionInternal.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/game/Services.h"
#include "playback/game/compat/OptionsCompat.h"
#include "playback/game/compat/SdkCompat.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/runtime/ClientTickHooks.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/visuals/ReplayHudHooks.h"
#include "playback/visuals/ReplaySubjectHideHooks.h"

#include "ll/api/thread/ServerThreadExecutor.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/DynamicRenderOffsetComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/MovementWasCorrectedComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/RenderRotationComponent.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/PacketSender.h"
#include "mc/network/packet/PlayerActionPacket.h"
#include "mc/network/packet/PlayerActionType.h"
#include "mc/world/actor/ActorCategory.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/actor/player/Inventory.h"
#include "mc/world/actor/player/PlayerInventory.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/actor/player/TrustedSkinFlag.h"
#include "mc/world/attribute/AttributeData.h"
#include "mc/world/attribute/AttributeInstance.h"
#include "mc/world/attribute/AttributeModificationContext.h"
#include "mc/world/attribute/AttributeModifier.h"
#include "mc/world/attribute/SharedAttributes.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/phys/HitResult.h"
#include "mc/world/phys/HitResultType.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::replay {
using namespace playback::core::action;
using namespace playback::packet;
using namespace playback::record;
using namespace detail;

namespace detail {

// The attributes the HUD draws: hearts, absorption, hunger, saturation and the experience bar.
std::array<Attribute const*, 6> hudAttributes() {
    return {
        &SharedAttributes::HEALTH(),
        &SharedAttributes::ABSORPTION(),
        &Player::HUNGER(),
        &Player::SATURATION(),
        &Player::LEVEL(),
        &Player::EXPERIENCE(),
    };
}

bool isHudAttribute(HashedString const& name) {
    auto const attributes = hudAttributes();
    return std::any_of(attributes.begin(), attributes.end(), [&](Attribute const* attribute) {
        return *attribute->mName == name;
    });
}

bool isValidAttributeInstance(AttributeInstance const* ptr) { return game::compat::isValidAttributeInstance(ptr); }

void updateAttributeValue(
    AttributeData const&          data,
    AttributeInstanceRef          instance,
    AttributeModificationContext& context
) {
    BaseAttributeMap::updateAttribute(data, instance, context);
}

template <class MapT>
void notifyAttributeModified(MapT& attributes, AttributeInstance& instance) {
    if constexpr (requires { attributes.mOnAttributeModified.get(); }) {
        if (auto const onModified = attributes.mOnAttributeModified.get()) {
            (attributes.*onModified)(instance);
        }
    } else if constexpr (requires { attributes.mOnAttributeModified; }) {
        if (auto const onModified = attributes.mOnAttributeModified) {
            (attributes.*onModified)(instance);
        }
    }
}

// BaseAttributeMap::updateAttribute applies value changes via AttributeInstance::addBuff, whose
// HealthAttributeDelegate rejects decreases on the invulnerable spectator observer and reverts
// mCurrentValue. Write the target value directly before and after updateAttribute so modifiers,
// bounds, defaults, and attribute-modified notifications still follow the normal update path.
void applyHudAttribute(BaseAttributeMap& attributes, AttributeData const& data, AttributeInstanceRef instance) {
    if (!instance.mPtr) return;
    if (std::isfinite(data.mCurrentValue)) {
        instance.mPtr->mCurrentValue = data.mCurrentValue;
    }
    AttributeModificationContext context{};
    context.mAttributeMap = &attributes;
    updateAttributeValue(data, instance, context);
    auto const minValue = std::min<float>(instance.mPtr->mCurrentMinValue, instance.mPtr->mCurrentMaxValue);
    auto const maxValue = std::max<float>(instance.mPtr->mCurrentMinValue, instance.mPtr->mCurrentMaxValue);
    if (std::isfinite(data.mCurrentValue) && std::isfinite(minValue) && std::isfinite(maxValue)) {
        auto const clampedValue = std::clamp<float>(data.mCurrentValue, minValue, maxValue);
        if (instance.mPtr->mCurrentValue != clampedValue) {
            instance.mPtr->mCurrentValue = clampedValue;
            notifyAttributeModified(attributes, *instance.mPtr);
        }
    }
}

void forceFirstPersonCamera() {
    auto client = playback::game::clientInstance();
    if (!client) return;
    game::compat::forceFirstPersonViewPerspective(*client);
}

} // namespace detail

namespace {

// Played ticks a missing entity subject keeps its choice before the view returns to the recorder.
constexpr int EntitySubjectGraceTicks = 20;

// First line of a name tag without its § formatting codes.
std::string plainNameTag(std::string const& tag) {
    std::string out;
    out.reserve(tag.size());
    for (size_t i = 0; i < tag.size(); ++i) {
        char const c = tag[i];
        if (c == '\n' || c == '\r') break;
        // § is C2 A7 in UTF-8; the code that follows it is one ASCII character.
        if (static_cast<unsigned char>(c) == 0xC2 && i + 1 < tag.size()
            && static_cast<unsigned char>(tag[i + 1]) == 0xA7) {
            i += 2;
            continue;
        }
        out.push_back(c);
    }
    auto const first = out.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    return out.substr(first, out.find_last_not_of(' ') - first + 1);
}

std::string entityTypeLabel(Actor const& actor) {
    std::string type = actor.getTypeName();
    if (type.starts_with("minecraft:")) type.erase(0, 10);
    return type;
}

// Feet to eyes. A mob's position is its feet, unlike a player's.
float entityEyeHeight(Actor const& actor) {
    float const eye = actorEyePos(actor).y - actor.getPosition().y;
    if (std::isfinite(eye) && eye > 0.05f && eye < 64.0f) return eye;
    auto const& box    = actor.getAABB();
    float const height = box.max.y - box.min.y;
    return std::isfinite(height) && height > 0.0f ? height * 0.85f : 0.0f;
}

std::optional<FollowedHudMirror::SavedAttribute> readHudAttribute(Actor& actor, Attribute const& attribute) {
    auto const* value = game::compat::findActorAttributeInstance(actor, attribute);
    if (!value) return std::nullopt;
    return FollowedHudMirror::SavedAttribute{
        *attribute.mName,
        value->mCurrentValue,
        value->mCurrentMinValue,
        value->mCurrentMaxValue,
        value->mDefaultValue,
        value->mDefaultMinValue,
        value->mDefaultMaxValue,
    };
}

void writeHudAttribute(Player& observer, FollowedHudMirror::SavedAttribute const& value) {
    auto const& attribute = Attribute::getByName(value.name);
    if (*attribute.mName != value.name) return;
    auto* attributes = mutableAttributesOf(observer);
    if (!attributes) return;
    auto instance = mutableAttributeInstance(*attributes, attribute);
    if (!isValidAttributeInstance(instance.mPtr)) return;
    // Built from the live instance so the modifiers stay; only the values are replaced.
    AttributeData data{*instance.mPtr};
    data.mCurrentValue    = value.current;
    data.mMinValue        = value.min;
    data.mMaxValue        = value.max;
    data.mDefaultValue    = value.defaultValue;
    data.mDefaultMinValue = value.defaultMin;
    data.mDefaultMaxValue = value.defaultMax;
    if (value.name == *SharedAttributes::HEALTH().mName && data.mCurrentValue < 1.0f) data.mCurrentValue = 1.0f;
    detail::applyHudAttribute(*attributes, data, instance);
}

// Like vanilla third person: back along the view ray from the eyes, stopping short of the first camera-blocking block.
keyframe::CameraRenderState thirdPersonFollowPose(Player& observer, keyframe::CameraRenderState state) {
    constexpr float Distance     = 4.0f;
    constexpr float WallMargin   = 0.2f;
    constexpr float DegToRadians = 0.017453292519943295f;
    float const     yaw          = state.yaw * DegToRadians;
    float const     pitch        = state.pitch * DegToRadians;
    // Opposite of the view direction {-sin(yaw)cos(pitch), -sin(pitch), cos(yaw)cos(pitch)}.
    float const backX = std::sin(yaw) * std::cos(pitch);
    float const backY = std::sin(pitch);
    float const backZ = -std::cos(yaw) * std::cos(pitch);
    Vec3 const  eye{state.x, state.y, state.z};
    Vec3 const  target{eye.x + backX * Distance, eye.y + backY * Distance, eye.z + backZ * Distance};

    float      distance = Distance;
    auto const hit      = observer.getDimensionBlockSource().clip(
        eye,
        target,
        false,
        ShapeType::CollisionForCamera,
        static_cast<int>(Distance) + 1,
        false,
        false,
        nullptr,
        [](BlockSource const&, Block const&, bool) { return true; },
        false
    );
    if (hit.mType == HitResultType::Tile) {
        float const dx = hit.mPos.x - eye.x;
        float const dy = hit.mPos.y - eye.y;
        float const dz = hit.mPos.z - eye.z;
        distance       = std::clamp(std::sqrt(dx * dx + dy * dy + dz * dz) - WallMargin, 0.0f, Distance);
    }
    state.x = eye.x + backX * distance;
    state.y = eye.y + backY * distance;
    state.z = eye.z + backZ * distance;
    return state;
}

// Parks a free-camera observer just outside the recorded player's view-dithering radius, falling back to other
// unobstructed directions when a wall or portal frame blocks the space directly behind them.
keyframe::CameraRenderState freeCameraSubjectPose(Player& observer, keyframe::CameraRenderState state) {
    constexpr float Distance         = 4.0f;
    constexpr float WallMargin       = 0.2f;
    constexpr float MinClearDistance = 2.0f;
    constexpr float DegToRadians     = 0.017453292519943295f;
    constexpr float RadToDegrees     = 57.29577951308232f;

    Vec3 const  eye{state.x, state.y, state.z};
    auto const  primary     = thirdPersonFollowPose(observer, state);
    float const pDx         = primary.x - eye.x;
    float const pDy         = primary.y - eye.y;
    float const pDz         = primary.z - eye.z;
    float const primaryDist = std::sqrt(pDx * pDx + pDy * pDy + pDz * pDz);
    if (primaryDist >= MinClearDistance) return primary;

    auto const probe = [&](float dirX, float dirY, float dirZ) {
        float const len = std::sqrt(dirX * dirX + dirY * dirY + dirZ * dirZ);
        float const nx  = len > 0.0f ? dirX / len : 0.0f;
        float const ny  = len > 0.0f ? dirY / len : 1.0f;
        float const nz  = len > 0.0f ? dirZ / len : 0.0f;
        Vec3 const  target{eye.x + nx * Distance, eye.y + ny * Distance, eye.z + nz * Distance};
        float       clippedDist = Distance;
        auto const  hit         = observer.getDimensionBlockSource().clip(
            eye,
            target,
            false,
            ShapeType::CollisionForCamera,
            static_cast<int>(Distance) + 1,
            false,
            false,
            nullptr,
            [](BlockSource const&, Block const&, bool) { return true; },
            false
        );
        if (hit.mType == HitResultType::Tile) {
            float const hx = hit.mPos.x - eye.x;
            float const hy = hit.mPos.y - eye.y;
            float const hz = hit.mPos.z - eye.z;
            clippedDist    = std::clamp(std::sqrt(hx * hx + hy * hy + hz * hz) - WallMargin, 0.0f, Distance);
        }
        Vec3 const clippedPos{eye.x + nx * clippedDist, eye.y + ny * clippedDist, eye.z + nz * clippedDist};
        return std::pair{clippedPos, clippedDist};
    };

    float const yaw    = state.yaw * DegToRadians;
    float const hBackX = std::sin(yaw);
    float const hBackZ = -std::cos(yaw);

    std::array<std::array<float, 3>, 5> const fallbacks{
        {
         {hBackX * 0.8660254f, 0.5f, hBackZ * 0.8660254f},
         {-hBackX, 0.0f, -hBackZ},
         {-hBackZ, 0.0f, hBackX},
         {hBackZ, 0.0f, -hBackX},
         {0.0f, 1.0f, 0.0f},
         }
    };

    Vec3  bestPos   = {primary.x, primary.y, primary.z};
    float bestDist  = primaryDist;
    bool  isPrimary = true;

    for (auto const& dir : fallbacks) {
        auto const [pos, dist] = probe(dir[0], dir[1], dir[2]);
        if (dist > bestDist) {
            bestPos   = pos;
            bestDist  = dist;
            isPrimary = false;
            if (bestDist >= MinClearDistance) break;
        }
    }

    auto result = state;
    result.x    = bestPos.x;
    result.y    = bestPos.y;
    result.z    = bestPos.z;
    if (!isPrimary) {
        float const dx    = eye.x - bestPos.x;
        float const dy    = eye.y - bestPos.y;
        float const dz    = eye.z - bestPos.z;
        float const horiz = std::hypot(dx, dz);
        if (horiz > 1e-4f) {
            result.yaw   = std::atan2(-dx, dz) * RadToDegrees;
            result.pitch = std::clamp(std::atan2(-dy, horiz) * RadToDegrees, -89.0f, 89.0f);
        } else {
            result.pitch = dy < 0.0f ? 89.0f : -89.0f;
        }
    }
    return result;
}

bool sameHudStack(ItemStack const& left, ItemStack const& right) {
    if (left.isNull() || right.isNull()) return left.isNull() && right.isNull();
    return left.getId() == right.getId() && left.hasSameAuxValue(right) && left.mCount == right.mCount
        && left.hasSameUserData(right);
}

constexpr std::array<SharedTypes::Legacy::ArmorSlot, 4> HudArmorSlots{
    SharedTypes::Legacy::ArmorSlot::Head,
    SharedTypes::Legacy::ArmorSlot::Torso,
    SharedTypes::Legacy::ArmorSlot::Legs,
    SharedTypes::Legacy::ArmorSlot::Feet,
};

// Servers such as Hive append "\nLevel N" to name tags. Menus and logs need a single line.
std::string firstNameLine(std::string name) {
    if (auto const cut = name.find_first_of("\r\n"); cut != std::string::npos) name.resize(cut);
    while (!name.empty() && name.back() == ' ') name.pop_back();
    return name;
}

} // namespace

void ReplaySession::parkReplayCameraAtPreview() {
    keyframe::setPreviewCameraApplied(false);
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler) return;
    if (pendingReplayDimension()) return;

    auto const sampleTime = getCameraRenderSampleTime();
    if (!sampleTime) return;
    auto const sample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Preview, *sampleTime);
    if (!sample) return;

    auto const lastPose = keyframe::takeLastPreviewPose();
    parkObserverAtPose(lastPose.value_or(sample->state));
}

void ReplaySession::parkObserverAtPose(keyframe::CameraRenderState const& pose) {
    Vec3 const feetPosition{pose.x, pose.y, pose.z};
    Vec2 const rotation{pose.pitch, pose.yaw};
    forceFirstPersonCamera();
    teleportReplayPlayer(feetPosition, rotation);
    cancelNativeMovementInterpolation(*mReplayPlayer, feetPosition, rotation, rotation.y);
    syncObserverServerPosition(feetPosition, rotation);
}

// On a paused seek, park the observer at the pose the preview timeline samples here.
void ReplaySession::updatePausedObserverPreview() {
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive || !mNetworkHandler) return;
    if (!isReplayWorldReady() || mDimensionTransition.pendingSnapshotApply() || isSeekPending()) return;
    if (!keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview)) {
        mPausedPreviewPose.reset();
        return;
    }
    // Player input owns the camera; only a new seek or a changed sample takes it back.
    if (editor::input::isGameInputCaptured()) return;

    auto const time = getCameraRenderSampleTime();
    if (!time) return;
    auto const sample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Preview, *time);
    if (!sample) {
        mPausedPreviewPose.reset();
        return;
    }

    auto const seekCount = seekFinishCount();
    if (mPausedPreviewPose == sample->state && mPausedPreviewSeekCount == seekCount) return;
    mPausedPreviewPose      = sample->state;
    mPausedPreviewSeekCount = seekCount;
    parkObserverAtPose(sample->state);
}

void ReplaySession::applyFollowView() {
    bool const active = isFollowViewActive();
    bool const third  = active && isFollowViewThirdPerson();
    if (active != mFollowViewApplied) {
        mFollowViewApplied = active;
        // The camera sits inside the followed player, so its own model would fill the view. The hide and hand
        // hooks stay installed for the whole replay; (un)hooking them here froze the game for seconds.
        visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Follow, active);
        mLastObserverServerSyncChunk.reset();
        mPausedPreviewPose.reset();
        // The server copy only moved on chunk changes while following; park it so its next correction does not
        // snap back.
        mFollowExitParkPending = !active;
    }
    if (third != mFollowViewThirdApplied) {
        mFollowViewThirdApplied = third;
        visuals::setReplaySubjectThirdPerson(third);
        mFollowHeldPose.reset();
    }
    if (isActive()) publishCompatSnapshot();
}

void ReplaySession::setFollowRecordedPlayer(bool follow) {
    if (mFollowRecordedPlayer.exchange(follow, std::memory_order_acq_rel) == follow) return;
    if (!follow) {
        mFollowThirdPerson.store(false, std::memory_order_release);
    } else {
        resetThirdPersonOrbit();
        mPreviewShotMode.store(PreviewShotMode::None, std::memory_order_release);
        mShotThirdPerson.store(false, std::memory_order_release);
        {
            std::lock_guard lock(mCompatShotMutex);
            mPreviewCustomThirdPerson = false;
            mPreviewCustomThirdPersonSubject.clear();
        }
        setShotSubject(std::nullopt);
    }
    applyFollowView();
    if (isActive()) publishCompatSnapshot();
    getLogger().debug("Observer {} the recorded player", follow ? "follows" : "stopped following");
}

void ReplaySession::setFollowThirdPerson(bool thirdPerson) {
    if (thirdPerson && !isFollowingRecordedPlayer()) thirdPerson = false;
    if (mFollowThirdPerson.exchange(thirdPerson, std::memory_order_acq_rel) == thirdPerson) return;
    if (thirdPerson) resetThirdPersonOrbit();
    applyFollowView();
    if (isActive()) publishCompatSnapshot();
    getLogger().debug("Follow view switched to {} person", thirdPerson ? "third" : "first");
}

void ReplaySession::resetThirdPersonOrbit() {
    std::lock_guard lock(mThirdPersonOrbitMutex);
    mThirdPersonOrbit.initialized = false;
    mThirdPersonOrbit.yaw         = 0.0f;
    mThirdPersonOrbit.pitch       = 15.0f;
    mThirdPersonOrbit.distance    = 4.0f;
    mThirdPersonOrbit.offset      = {0.0f, 0.0f, 0.0f};
}

void ReplaySession::adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) {
    if (!std::isfinite(deltaYaw)) deltaYaw = 0.0f;
    if (!std::isfinite(deltaPitch)) deltaPitch = 0.0f;
    if (!std::isfinite(deltaDistance)) deltaDistance = 0.0f;

    bool needsSample = false;
    {
        std::lock_guard lock(mThirdPersonOrbitMutex);
        needsSample = !mThirdPersonOrbit.initialized;
    }
    auto const sampled = needsSample ? sampleSubjectFollowState() : std::nullopt;

    std::lock_guard lock(mThirdPersonOrbitMutex);
    if (!mThirdPersonOrbit.initialized) {
        if (sampled) {
            mThirdPersonOrbit.yaw   = sampled->yaw;
            mThirdPersonOrbit.pitch = std::clamp(sampled->pitch, -89.0f, 89.0f);
        }
        mThirdPersonOrbit.distance    = 4.0f;
        mThirdPersonOrbit.offset      = {0.0f, 0.0f, 0.0f};
        mThirdPersonOrbit.initialized = true;
    }
    mThirdPersonOrbit.yaw   += deltaYaw;
    mThirdPersonOrbit.pitch  = std::clamp(mThirdPersonOrbit.pitch + deltaPitch, -89.0f, 89.0f);
    if (deltaDistance != 0.0f) {
        float const scaledDelta    = deltaDistance * std::clamp(mThirdPersonOrbit.distance * 0.25f, 0.35f, 3.0f);
        mThirdPersonOrbit.distance = std::clamp(mThirdPersonOrbit.distance + scaledDelta, 1.0f, 32.0f);
    }
}

void ReplaySession::adjustFreeCamera(float forward, float right, float up, float deltaYaw, float deltaPitch) {
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler || pendingReplayDimension()
        || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive || isFollowViewActive()) {
        return;
    }
    if (forward == 0.0f && right == 0.0f && up == 0.0f && deltaYaw == 0.0f && deltaPitch == 0.0f) {
        return;
    }
    Vec3 const pos = mReplayPlayer->getPosition();
    Vec2 const rot = mReplayPlayer->getRotation();
    auto const next = core::camera::applyFreeCameraStep(
        core::camera::FreeCameraPose{pos.x, pos.y, pos.z, rot.y, rot.x},
        forward,
        right,
        up,
        deltaYaw,
        deltaPitch
    );
    moveObserverTo(Vec3{next.x, next.y, next.z}, Vec2{next.pitchDeg, next.yawDeg});
}

ReplaySession::ThirdPersonOrbitSnapshot ReplaySession::thirdPersonOrbitSnapshot() const {
    auto const  sampled = sampleSubjectFollowState();
    float const fov     = sampled && sampled->fov > 0.0f ? sampled->fov : 70.0f;

    std::lock_guard lock(mThirdPersonOrbitMutex);
    if (mThirdPersonOrbit.initialized) {
        return {
            mThirdPersonOrbit.yaw,
            mThirdPersonOrbit.pitch,
            mThirdPersonOrbit.distance,
            mThirdPersonOrbit.offset,
            fov,
        };
    }
    if (sampled) {
        return {
            sampled->yaw,
            std::clamp(sampled->pitch, -89.0f, 89.0f),
            4.0f,
            {0.0f, 0.0f, 0.0f},
            fov,
        };
    }
    return {
        0.0f,
        15.0f,
        4.0f,
        {0.0f, 0.0f, 0.0f},
        fov
    };
}

void ReplaySession::setShotSubject(std::optional<std::string> subject) {
    {
        std::lock_guard lock(mReplayPlayersMutex);
        if (mShotSubject == subject) return;
        mShotSubject = std::move(subject);
    }
    mReplaySubjectEntityMissingTicks    = 0;
    mReplaySubjectEntityMissingLastTick = -1;
    rebindReplaySubject();
}

void ReplaySession::clearPreviewShot() {
    mPreviewShotMode.store(PreviewShotMode::None, std::memory_order_release);
    mShotThirdPerson.store(false, std::memory_order_release);
    {
        std::lock_guard lock(mCompatShotMutex);
        mPreviewCustomThirdPerson = false;
        mPreviewCustomThirdPersonSubject.clear();
    }
    setShotSubject(std::nullopt);
    applyFollowView();
}

// The user's explicit follow mode owns the view when active; otherwise the highest camera track under the playhead
// owns it (a keyframe track uses evaluator preview, a person track follows its subject).
void ReplaySession::updatePreviewShot() {
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) return;
    using state::editing::model::CameraKeyframeMode;
    auto                       mode = PreviewShotMode::None;
    std::optional<std::string> subject;
    bool                       third             = false;
    bool                       customThirdPerson = false;
    std::string                customThirdPersonSubject;
    // Captured player input and explicit follow mode own the camera over any track under the playhead.
    if (!editor::input::isGameInputCaptured() && !isFollowingRecordedPlayer()) {
        if (auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Preview)) {
            auto const time = getCameraRenderSampleTime();
            auto const shot = timeline->shotAt(time ? time->floorTick() : getCurrentTick());
            if (shot && shot.isEvaluatorDriven()) {
                mode = PreviewShotMode::Keyframe;
                if (shot.mode == CameraKeyframeMode::ThirdPerson && shot.thirdPersonCustom) {
                    customThirdPerson        = true;
                    customThirdPersonSubject = shot.subject;
                }
            } else if (shot) {
                mode    = PreviewShotMode::Person;
                subject = shot.subject;
                third   = shot.mode == CameraKeyframeMode::ThirdPerson;
            }
        }
    }
    mShotThirdPerson.store(third, std::memory_order_release);
    if (mPreviewShotMode.exchange(mode, std::memory_order_acq_rel) != mode) {
        getLogger().debug(
            "preview shot mode={} subject={} third={} tick={}",
            static_cast<int>(mode),
            subject.value_or(""),
            third,
            mCurrentTick
        );
    }
    {
        std::lock_guard lock(mCompatShotMutex);
        mPreviewCustomThirdPerson        = customThirdPerson;
        mPreviewCustomThirdPersonSubject = std::move(customThirdPersonSubject);
    }
    setShotSubject(std::move(subject));
    applyFollowView();
}

keyframe::CameraRenderState ReplaySession::thirdPersonView(keyframe::CameraRenderState const& eye) const {
    return mReplayPlayer ? thirdPersonFollowPose(*mReplayPlayer, eye) : eye;
}

std::optional<keyframe::CameraRenderState>
ReplaySession::sampleEntityAnchor(visuals::ReplaySampleTime const& time, std::string const& choice) const {
    std::optional<int64_t> rawId;
    if (choice.empty()) {
        std::lock_guard lock(mEntityAnchorMutex);
        rawId = mRecorderAnchorId;
    } else if (auto const parsed = parseEntityChoice(choice)) {
        rawId = *parsed;
    } else if (auto const resolved = resolveReplaySubjectId(choice)) {
        rawId = resolved->rawID;
    }
    if (!rawId) return std::nullopt;

    EntityAnchorMeta meta;
    {
        std::lock_guard lock(mEntityAnchorMutex);
        auto const      it = mEntityAnchors.find(*rawId);
        if (it == mEntityAnchors.end()) return std::nullopt;
        meta = it->second;
    }

    if (meta.renderKey) {
        if (auto const pose = visuals::sampleReplayEntityPose(
                *meta.renderKey,
                time,
                meta.isRecorder,
                meta.isPlayer,
                meta.eyeHeight,
                meta.postureOffsetY
            )) {
            return keyframe::CameraRenderState{
                pose->position.x,
                pose->position.y,
                pose->position.z,
                pose->yaw,
                pose->pitch,
                0.0f,
                70.0f,
            };
        }
    }

    if (!std::isfinite(meta.fallbackX) || !std::isfinite(meta.fallbackY) || !std::isfinite(meta.fallbackZ)) {
        return std::nullopt;
    }
    return keyframe::CameraRenderState{
        meta.fallbackX,
        meta.fallbackY,
        meta.fallbackZ,
        meta.fallbackYaw,
        meta.fallbackPitch,
        0.0f,
        70.0f,
    };
}

bool ReplaySession::isOnClientThread() const {
    auto const owner = mClientThreadId.load(std::memory_order_acquire);
    return owner != std::thread::id{} && owner == std::this_thread::get_id();
}

void ReplaySession::clearBlockPickState() {
    std::scoped_lock lock(mBlockPickMutex);
    mPendingBlockPick.reset();
    mCompletedBlockPick.reset();
}

void ReplaySession::processPendingBlockPick() {
    std::optional<PendingBlockPickRequest> request;
    {
        std::scoped_lock lock(mBlockPickMutex);
        if (!mPendingBlockPick) return;
        request = std::exchange(mPendingBlockPick, std::nullopt);
    }
    auto const       block = pickBlock(request->origin, request->direction, request->maxDistance);
    std::scoped_lock lock(mBlockPickMutex);
    mCompletedBlockPick = CompletedBlockPick{request->token, block};
}

uint64_t ReplaySession::requestBlockPick(
    state::editing::model::Vec3 const& origin,
    state::editing::model::Vec3 const& direction,
    float                              maxDistance
) {
    std::scoped_lock lock(mBlockPickMutex);
    uint64_t const   token = mNextBlockPickToken++;
    if (mNextBlockPickToken == 0) ++mNextBlockPickToken;
    mPendingBlockPick = PendingBlockPickRequest{token, origin, direction, maxDistance};
    return token;
}

ReplaySession::BlockPickResult ReplaySession::pollBlockPick(uint64_t token) const {
    if (token == 0) return {};
    std::scoped_lock lock(mBlockPickMutex);
    if (!mCompletedBlockPick || mCompletedBlockPick->token != token) return {};
    return BlockPickResult{true, mCompletedBlockPick->block};
}

state::editing::model::Vec3 ReplaySession::clipCameraRay(
    state::editing::model::Vec3 const& anchor,
    state::editing::model::Vec3 const& target
) const {
    // BlockSource is only safe on the client main thread; other threads fall back to the unclipped target.
    if (!isOnClientThread()) return target;
    if (!mReplayPlayer || !mReplayWorldJoined || pendingReplayDimension()) return target;
    float const dx       = target.x - anchor.x;
    float const dy       = target.y - anchor.y;
    float const dz       = target.z - anchor.z;
    float const distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(distance) || distance <= 1e-4f) return target;

    constexpr float WallMargin = 0.2f;
    ::Vec3 const    start{anchor.x, anchor.y, anchor.z};
    ::Vec3 const    end{target.x, target.y, target.z};
    auto const      hit = mReplayPlayer->getDimensionBlockSource().clip(
        start,
        end,
        false,
        ShapeType::CollisionForCamera,
        static_cast<int>(std::ceil(distance)) + 1,
        false,
        false,
        nullptr,
        [](BlockSource const&, Block const&, bool) { return true; },
        false
    );
    if (hit.mType != HitResultType::Tile) return target;

    float const hx      = hit.mPos.x - anchor.x;
    float const hy      = hit.mPos.y - anchor.y;
    float const hz      = hit.mPos.z - anchor.z;
    float const hitDist = std::sqrt(hx * hx + hy * hy + hz * hz);
    float const clamped = std::clamp(hitDist - WallMargin, 0.0f, distance);
    float const scale   = clamped / distance;
    return {anchor.x + dx * scale, anchor.y + dy * scale, anchor.z + dz * scale};
}

std::optional<std::array<int, 3>> ReplaySession::pickBlock(
    state::editing::model::Vec3 const& origin,
    state::editing::model::Vec3 const& direction,
    float                              maxDistance
) const {
    // BlockSource is only safe on the client main thread; off-thread callers must use requestBlockPick/pollBlockPick.
    if (!isOnClientThread()) return std::nullopt;
    if (!mReplayPlayer || !mReplayWorldJoined || pendingReplayDimension()) return std::nullopt;
    if (!std::isfinite(maxDistance) || maxDistance <= 0.0f) return std::nullopt;
    if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z)) return std::nullopt;
    if (!std::isfinite(direction.x) || !std::isfinite(direction.y) || !std::isfinite(direction.z)) return std::nullopt;
    float const lenSq = direction.x * direction.x + direction.y * direction.y + direction.z * direction.z;
    if (!std::isfinite(lenSq)) return std::nullopt;
    float const len = std::sqrt(lenSq);
    if (len <= 1e-5f) return std::nullopt;
    state::editing::model::Vec3 const dir{direction.x / len, direction.y / len, direction.z / len};
    // Short segments, like the camera clip: one long ray can end in unloaded chunks before reaching nearby terrain.
    constexpr float Segment = 16.0f;
    auto&           region  = mReplayPlayer->getDimensionBlockSource();
    for (float from = 0.0f; from < maxDistance; from += Segment) {
        float const  to = std::min(maxDistance, from + Segment);
        ::Vec3 const start{origin.x + dir.x * from, origin.y + dir.y * from, origin.z + dir.z * from};
        ::Vec3 const end{origin.x + dir.x * to, origin.y + dir.y * to, origin.z + dir.z * to};
        auto const   hit = region.clip(
            start,
            end,
            false,
            ShapeType::Outline,
            static_cast<int>(Segment) + 1,
            false,
            false,
            nullptr,
            [](BlockSource const&, Block const&, bool) { return true; },
            false
        );
        if (hit.mType == HitResultType::Tile) return std::array<int, 3>{hit.mBlock.x, hit.mBlock.y, hit.mBlock.z};
    }
    return std::nullopt;
}

void ReplaySession::parkObserverAfterFollow() {
    if (!mFollowExitParkPending) return;
    // An export drives the observer and syncs it when it ends; a dimension change teleports it on both sides.
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive || pendingReplayDimension()) {
        mFollowExitParkPending = false;
        return;
    }
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler) return;
    mFollowExitParkPending = false;
    if (auto const pose = mFollowHeldPose ? mFollowHeldPose : sampleSubjectFollowState()) {
        auto landed = *pose;
        if (!editor::input::isGameInputCaptured()) {
            if (auto const subject = sampleSubjectFollowState()) {
                float const dx = landed.x - subject->x;
                float const dy = landed.y - subject->y;
                float const dz = landed.z - subject->z;
                if (dx * dx + dy * dy + dz * dz < 1.0f) {
                    landed = freeCameraSubjectPose(*mReplayPlayer, *subject);
                }
            }
        }
        parkObserverAtPose(landed);
        return;
    }
    // No pose to park at (a seek is streaming in): pin the server to where following left the client.
    auto const position = mReplayPlayer->getPosition();
    auto const rotation = mReplayPlayer->getRotation();
    syncObserverServerPosition(position, rotation);
}

// The preview moved the server copy only on chunk changes; once it stops driving the observer, pin the server.
void ReplaySession::releasePreviewObserver() {
    mLastObserverServerSyncChunk.reset();
    if (!std::exchange(mObserverPreviewInRange, false)) return;
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler) return;
    teleportReplayPlayer(mLastObserverPreviewFeet, mLastObserverPreviewRotation);
    cancelNativeMovementInterpolation(
        *mReplayPlayer,
        mLastObserverPreviewFeet,
        mLastObserverPreviewRotation,
        mLastObserverPreviewRotation.y
    );
    syncObserverServerPosition(mLastObserverPreviewFeet, mLastObserverPreviewRotation);
}

void ReplaySession::rememberReplayPlayer(std::string uuid, std::string name, ActorUniqueID id, bool recorder) {
    name = firstNameLine(std::move(name));
    std::lock_guard lock(mReplayPlayersMutex);
    auto const      found = mReplayPlayers.find(uuid);
    if (found == mReplayPlayers.end()) {
        mReplayPlayers.emplace(std::move(uuid), ReplayPlayerRecord{id, std::move(name), recorder, true});
        return;
    }
    found->second.id       = id;
    found->second.recorder = recorder;
    found->second.present  = true;
    if (!name.empty()) found->second.name = std::move(name);
}

void ReplaySession::noteReplayIdentity(std::string uuid, std::string name, ActorUniqueID id, bool recorder) {
    name = firstNameLine(std::move(name));
    std::lock_guard lock(mReplayPlayersMutex);
    auto const      found = mReplayPlayers.find(uuid);
    if (found == mReplayPlayers.end()) {
        mReplayPlayers.emplace(std::move(uuid), ReplayPlayerRecord{id, std::move(name), recorder, false});
        return;
    }
    found->second.id       = id;
    found->second.recorder = recorder;
    if (!name.empty()) found->second.name = std::move(name);
}

void ReplaySession::forgetReplayIdentity(std::string const& uuid) {
    std::lock_guard lock(mReplayPlayersMutex);
    mReplayPlayers.erase(uuid);
}

void ReplaySession::markReplayPlayerAbsent(ActorUniqueID id) {
    std::lock_guard lock(mReplayPlayersMutex);
    for (auto& [uuid, record] : mReplayPlayers) {
        (void)uuid;
        if (record.id == id) record.present = false;
    }
}

void ReplaySession::clearReplayPlayers(bool clearChoice) {
    restoreObserverSkin();
    std::lock_guard lock(mReplayPlayersMutex);
    if (!clearChoice) {
        for (auto& [uuid, record] : mReplayPlayers) {
            (void)uuid;
            record.present = false;
        }
        return;
    }
    mReplayPlayers.clear();
    mReplaySubjectChoice.clear();
    mShotSubject.reset();
    mReplaySubjectGapChoice.clear();
    mReplaySubjectEntityMissingTicks    = 0;
    mReplaySubjectEntityMissingLastTick = -1;
    {
        std::lock_guard entitiesLock(mReplayEntitiesMutex);
        mReplayEntities.clear();
    }
    {
        std::lock_guard anchorLock(mEntityAnchorMutex);
        mEntityAnchors.clear();
        mRecorderAnchorId.reset();
    }
    mObserverOriginalSkin.reset();
    mObserverSkinApplied = false;
}

void ReplaySession::refreshReplayPlayerRoster() {
    if (!mReplayPlayer || pendingReplayDimension() || mDimensionTransition.pendingSnapshotApply()
        || chunkInjectionHoldsReplay())
        return;

    auto&      level     = mReplayPlayer->getLevel();
    auto const dimension = mReplayPlayer->getDimensionId();
    auto const actors    = level.getRuntimeActorList();
    struct LivePlayer {
        ActorUniqueID id;
        std::string   name;
        bool          recorder{};
    };
    std::unordered_map<std::string, LivePlayer> live;
    live.reserve(actors.size());
    auto const collectPlayer = [&](Player const& player) {
        if (&player == mReplayPlayer || player.getDimensionId() != dimension) return;
        std::string uuid = player.getUuid().asString();
        if (uuid.empty()) return;
        auto const uniqueId = player.getOrCreateUniqueID();
        bool const recorder = mRecordedLocalPlayerId && uniqueId == *mRecordedLocalPlayerId;
        live.insert_or_assign(std::move(uuid), LivePlayer{uniqueId, firstNameLine(player.getNameTag()), recorder});
    };
    for (auto const* actor : actors) {
        if (!actor || !actor->isPlayer()) continue;
        collectPlayer(static_cast<Player const&>(*actor));
    }
    level.forEachPlayer([&](Player& player) {
        collectPlayer(player);
        return true;
    });

    std::lock_guard                 lock(mReplayPlayersMutex);
    bool                            changed = false;
    std::unordered_set<std::string> spawned;
    spawned.reserve(live.size());
    for (auto& [uuid, info] : live) {
        spawned.insert(uuid);
        auto const found = mReplayPlayers.find(uuid);
        if (found == mReplayPlayers.end()) {
            auto name = info.name.empty() ? uuid : std::move(info.name);
            mReplayPlayers.emplace(uuid, ReplayPlayerRecord{info.id, std::move(name), info.recorder, true});
            changed = true;
            continue;
        }
        auto& record = found->second;
        if (record.id != info.id || record.recorder != info.recorder || !record.present) changed = true;
        record.id       = info.id;
        record.recorder = info.recorder;
        record.present  = true;
        // The player list name is the identity; the name tag only fills a missing one.
        bool const unnamed = record.name.empty() || record.name == uuid;
        if (unnamed && !info.name.empty() && record.name != info.name) {
            record.name = std::move(info.name);
            changed     = true;
        }
    }
    for (auto& [uuid, record] : mReplayPlayers) {
        if (spawned.contains(uuid) || !record.present) continue;
        record.present = false;
        changed        = true;
    }
    if (!changed) return;
    int present = 0;
    for (auto const& [uuid, record] : mReplayPlayers) {
        (void)uuid;
        if (record.present) ++present;
    }
    getLogger().debug(
        "replay player list refreshed present={} identity={} tick={}",
        present,
        mReplayPlayers.size(),
        mCurrentTick
    );
}

std::string ReplaySession::replaySubjectChoice() const {
    std::lock_guard lock(mReplayPlayersMutex);
    return mShotSubject ? *mShotSubject : mReplaySubjectChoice;
}

std::string ReplaySession::userReplaySubjectChoice() const {
    std::lock_guard lock(mReplayPlayersMutex);
    return mReplaySubjectChoice;
}

std::vector<ReplaySession::ReplayPlayerInfo> ReplaySession::replayPlayers() const {
    std::vector<ReplayPlayerInfo> recorder;
    std::vector<ReplayPlayerInfo> others;
    {
        std::lock_guard lock(mReplayPlayersMutex);
        recorder.reserve(mReplayPlayers.size());
        for (auto const& [uuid, record] : mReplayPlayers) {
            ReplayPlayerInfo info{uuid, record.name, record.recorder, record.present};
            if (record.recorder) recorder.push_back(std::move(info));
            else others.push_back(std::move(info));
        }
    }
    auto const byName = [](ReplayPlayerInfo const& a, ReplayPlayerInfo const& b) { return a.name < b.name; };
    std::sort(recorder.begin(), recorder.end(), byName);
    std::sort(others.begin(), others.end(), byName);
    recorder.insert(recorder.end(), others.begin(), others.end());
    return recorder;
}

void ReplaySession::setReplaySubjectChoice(std::string uuid) {
    bool changed = false;
    {
        std::lock_guard lock(mReplayPlayersMutex);
        changed              = mReplaySubjectChoice != uuid;
        mReplaySubjectChoice = std::move(uuid);
    }
    if (changed) {
        mReplaySubjectEntityMissingTicks    = 0;
        mReplaySubjectEntityMissingLastTick = -1;
        resetThirdPersonOrbit();
        getLogger().debug("replay subject choice={}", replaySubjectChoice());
    }
    rebindReplaySubject();
}

std::optional<int64_t> ReplaySession::parseEntityChoice(std::string_view choice) {
    return core::replay::parseEntityChoice(choice);
}

std::optional<ActorUniqueID> ReplaySession::resolveReplaySubjectId(std::string const& choice) const {
    if (choice.empty()) return mRecordedLocalPlayerId;
    if (auto const raw = parseEntityChoice(choice)) return ActorUniqueID{*raw};
    std::lock_guard lock(mReplayPlayersMutex);
    auto const      it = mReplayPlayers.find(choice);
    if (it == mReplayPlayers.end()) return std::nullopt;
    return it->second.id;
}

std::optional<int64_t> ReplaySession::resolveReplaySubjectRawId(std::string const& choice) const {
    auto const id = resolveReplaySubjectId(choice);
    if (!id) return std::nullopt;
    return id->rawID;
}

void ReplaySession::refreshReplayEntityList() {
    std::vector<ReplayEntityInfo>                 entities;
    std::unordered_map<int64_t, EntityAnchorMeta> anchors;
    std::optional<int64_t>                        recorderAnchorId;
    if (mReplayPlayer) {
        auto&                                    level    = mReplayPlayer->getLevel();
        auto const                               observer = mReplayPlayer->getPosition();
        std::unordered_map<int64_t, std::string> playerUuids;
        {
            std::lock_guard lock(mReplayPlayersMutex);
            for (auto const& [uuid, record] : mReplayPlayers) playerUuids.emplace(record.id.rawID, uuid);
        }

        auto processEntity = [&](ActorUniqueID const& id, bool addToList) {
            Actor* actor = level.fetchEntity(id, false);
            if (!actor || actor == mReplayPlayer || actor->mRemoved) return;
            bool const player = actor->isPlayer();
            bool const isMob  = !player && actor->hasCategory(ActorCategory::Mob);
            if ((player || isMob) && !actor->isAlive()) return;

            bool const isRecorder = player && mRecordedLocalPlayerId && *mRecordedLocalPlayerId == id;
            if (isRecorder) recorderAnchorId = id.rawID;

            auto const  position  = actor->getPosition();
            auto const& box       = actor->getAABB();
            float const boxHeight = std::isfinite(box.max.y - box.min.y) ? std::max(0.0f, box.max.y - box.min.y) : 0.0f;

            float eyeHeight = 0.0f;
            if (!player) {
                if (isMob) {
                    eyeHeight = entityEyeHeight(*actor);
                } else {
                    float const eye = actorEyePos(*actor).y - position.y;
                    if (std::isfinite(eye) && eye > 0.05f && eye < 64.0f) {
                        eyeHeight = eye;
                    } else if (boxHeight > 0.05f) {
                        eyeHeight = boxHeight * 0.5f;
                    }
                }
            }

            float postureOffsetY = 0.0f;
            if (player && !isRecorder) {
                if (actor->getStatusFlag(ActorFlags::Swimming) || actor->getStatusFlag(ActorFlags::Crawling)
                    || actor->getStatusFlag(ActorFlags::Gliding)) {
                    postureOffsetY = -1.22f;
                } else if (actor->getStatusFlag(ActorFlags::Sneaking)) {
                    postureOffsetY = -0.35f;
                }
            }

            std::optional<visuals::EntityRenderKey> renderKey;
            if (auto const rk = mEntityRenderKeys.find(id); rk != mEntityRenderKeys.end()) {
                renderKey = rk->second;
            } else {
                renderKey = replayEntityRenderKey(level, id);
            }

            auto const       pose = replayRenderPose(*actor);
            EntityAnchorMeta meta;
            meta.renderKey      = renderKey;
            meta.isRecorder     = isRecorder;
            meta.isPlayer       = player;
            meta.eyeHeight      = eyeHeight;
            meta.postureOffsetY = postureOffsetY;
            meta.fallbackX      = pose.position.x;
            meta.fallbackY      = pose.position.y + (player ? (isRecorder ? 0.0f : postureOffsetY) : eyeHeight);
            meta.fallbackZ      = pose.position.z;
            meta.fallbackYaw    = player ? pose.yaw : pose.headYaw;
            meta.fallbackPitch  = pose.pitch;
            anchors.insert_or_assign(id.rawID, meta);

            if (!addToList) return;

            ReplayEntityInfo info;
            info.player   = player;
            info.mob      = isMob;
            info.filter   = static_cast<uint8_t>(visuals::replayEntityFilterCategory(*actor));
            info.recorder = isRecorder;
            if (isRecorder) {
                // the empty choice
            } else if (player) {
                auto const uuid = playerUuids.find(id.rawID);
                if (uuid == playerUuids.end()) return;
                info.choice = uuid->second;
            } else {
                info.choice = entityChoice(id.rawID);
            }
            info.label = plainNameTag(actor->getNameTag());
            if (info.label.empty()) info.label = entityTypeLabel(*actor);
            info.x      = position.x;
            info.y      = player ? box.min.y : position.y;
            info.z      = position.z;
            info.height = boxHeight > 0.0f ? boxHeight : 1.0f;
            if (!std::isfinite(info.x) || !std::isfinite(info.y) || !std::isfinite(info.z)) return;
            float const dx = info.x - observer.x;
            float const dy = info.y - observer.y;
            float const dz = info.z - observer.z;
            info.distance  = std::sqrt(dx * dx + dy * dy + dz * dz);
            entities.push_back(std::move(info));
        };

        // Every recorded add, not only the actors that moved: a stationary entity has no render key yet.
        entities.reserve(mRecordedEntityIds.size());
        anchors.reserve(mRecordedEntityIds.size() + 1);
        for (auto const& id : mRecordedEntityIds) processEntity(id, true);
        if (mRecordedLocalPlayerId && !anchors.contains(mRecordedLocalPlayerId->rawID)) {
            processEntity(*mRecordedLocalPlayerId, true);
        }

        std::sort(entities.begin(), entities.end(), [](ReplayEntityInfo const& a, ReplayEntityInfo const& b) {
            return a.distance < b.distance;
        });
    }
    {
        std::lock_guard anchorLock(mEntityAnchorMutex);
        mEntityAnchors    = std::move(anchors);
        mRecorderAnchorId = recorderAnchorId;
    }
    std::lock_guard lock(mReplayEntitiesMutex);
    mReplayEntities = std::move(entities);
}

std::vector<ReplaySession::ReplayEntityInfo> ReplaySession::replayEntities() const {
    std::lock_guard lock(mReplayEntitiesMutex);
    return mReplayEntities;
}

std::string ReplaySession::replaySubjectLabel(std::string const& choice) const {
    {
        std::lock_guard lock(mReplayEntitiesMutex);
        for (auto const& entity : mReplayEntities) {
            if (entity.choice == choice) return entity.label;
        }
    }
    std::lock_guard lock(mReplayPlayersMutex);
    if (auto const it = mReplayPlayers.find(choice); it != mReplayPlayers.end() && !it->second.name.empty()) {
        return it->second.name;
    }
    return choice;
}

void ReplaySession::applyObserverSkin(SerializedSkinRef const& skin) {
    if (!mReplayPlayer || !skin.mSkinImpl) return;
    if (!mObserverOriginalSkin) {
        auto const& current = mReplayPlayer->mSkin;
        if (current && current->mSkinImpl) {
            mObserverOriginalSkin  = std::make_unique<SerializedSkinRef>();
            *mObserverOriginalSkin = *current;
        }
    }
    mReplayPlayer->updateSkin(skin, static_cast<int>(mReplayPlayer->getClientSubId()));
    mReplayPlayer->mFirstPersonAnimationComponent.reset();
    mObserverSkinApplied = true;
}

void ReplaySession::restoreObserverSkin() {
    if (!mObserverSkinApplied || !mReplayPlayer || !mObserverOriginalSkin || !mObserverOriginalSkin->mSkinImpl) {
        mObserverSkinApplied = false;
        return;
    }
    mReplayPlayer->updateSkin(*mObserverOriginalSkin, static_cast<int>(mReplayPlayer->getClientSubId()));
    mReplayPlayer->mFirstPersonAnimationComponent.reset();
    mObserverSkinApplied = false;
    getLogger().debug("replay observer skin restored");
}

void ReplaySession::restoreFollowedPlayerHud() {
    if (!mFollowedHudMirror || !mFollowedHudMirror->active) {
        mFollowedHudMirror.reset();
        return;
    }
    auto* observer = mReplayPlayer;
    auto  mirror   = std::move(mFollowedHudMirror);
    if (!observer) return;

    auto& inventory = observer->getInventory();
    for (int slot = 0; slot < 9; ++slot) inventory.setItem(slot, mirror->savedHotbar[static_cast<size_t>(slot)]);
    for (size_t index = 0; index < HudArmorSlots.size(); ++index) {
        observer->setArmor(HudArmorSlots[index], mirror->savedArmor[index]);
    }
    observer->setOffhandSlot(mirror->savedOffhand);
    if (observer->mInventory) (void)observer->mInventory->selectSlot(mirror->savedSelected, ContainerID::Inventory);
    for (auto const& attribute : mirror->savedAttributes) writeHudAttribute(*observer, attribute);
    getLogger().debug(
        "replay hud restored selected={} attributes={} diverted={}",
        mirror->savedSelected,
        mirror->savedAttributes.size(),
        mirror->diverted
    );
}

void ReplaySession::syncFollowedPlayerHud() {
    if (!mReplayPlayer) {
        restoreFollowedPlayerHud();
        return;
    }
    bool const showOther =
        visuals::isReplaySubjectViewDriven() && visuals::hasReplaySubject() && !visuals::isReplaySubjectRecorder();
    if (!showOther) {
        restoreFollowedPlayerHud();
        if (visuals::isReplaySubjectViewDriven() && visuals::isReplaySubjectRecorder() && mRecordedLocalPlayerId) {
            Actor* recorded = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false);
            if (recorded && recorded->isPlayer()) {
                visuals::setReplayHudGameType(static_cast<int>(static_cast<Player*>(recorded)->getPlayerGameType()));
            }
        }
        return;
    }

    std::string const choice = replaySubjectChoice();
    if (choice.empty()) {
        restoreFollowedPlayerHud();
        return;
    }
    ActorUniqueID id;
    std::string   name;
    {
        std::lock_guard lock(mReplayPlayersMutex);
        auto const      found = mReplayPlayers.find(choice);
        if (found == mReplayPlayers.end() || !found->second.present || found->second.recorder) {
            restoreFollowedPlayerHud();
            return;
        }
        id   = found->second.id;
        name = found->second.name;
    }
    Actor* actor = mReplayPlayer->getLevel().fetchEntity(id, false);
    if (!actor || actor == mReplayPlayer || !actor->isPlayer()) {
        restoreFollowedPlayerHud();
        return;
    }

    auto& subject = static_cast<Player&>(*actor);
    auto  mode    = subject.getPlayerGameType();
    if (mode == GameType::Spectator || mode == GameType::Default || mode == GameType::Undefined) {
        mode = GameType::Survival;
    }
    visuals::setReplayHudGameType(static_cast<int>(mode));

    if (!mFollowedHudMirror) mFollowedHudMirror = std::make_unique<FollowedHudMirror>();
    auto& mirror    = *mFollowedHudMirror;
    auto& inventory = mReplayPlayer->getInventory();
    if (!mirror.active || mirror.subjectId != id) {
        if (mirror.active) {
            for (auto& written : mirror.writtenHotbar) written = ItemStack{};
            for (auto& written : mirror.writtenArmor) written = ItemStack{};
            mirror.writtenOffhand  = ItemStack{};
            mirror.writtenSelected = -1;
        } else {
            for (int slot = 0; slot < 9; ++slot)
                mirror.savedHotbar[static_cast<size_t>(slot)] = inventory.getItem(slot);
            for (size_t index = 0; index < HudArmorSlots.size(); ++index) {
                mirror.savedArmor[index] = mReplayPlayer->getArmor(HudArmorSlots[index]);
            }
            mirror.savedOffhand  = mReplayPlayer->getOffhandSlot();
            mirror.savedSelected = mReplayPlayer->getSelectedItemSlot();
            mirror.savedAttributes.clear();
            for (auto const* attribute : hudAttributes()) {
                if (auto value = readHudAttribute(*mReplayPlayer, *attribute)) {
                    mirror.savedAttributes.push_back(std::move(*value));
                }
            }
        }
        mirror.subjectId  = id;
        mirror.active     = true;
        mirror.forceWrite = true;
        getLogger().debug("replay hud mirrored name={}", name);
    } else {
        // Anything that changed the observer behind the mirror's back is the recorder's own state; keep it for the
        // restore.
        for (int slot = 0; slot < 9; ++slot) {
            auto const& live = inventory.getItem(slot);
            if (!sameHudStack(live, mirror.writtenHotbar[static_cast<size_t>(slot)])) {
                mirror.savedHotbar[static_cast<size_t>(slot)] = live;
            }
        }
        for (size_t index = 0; index < HudArmorSlots.size(); ++index) {
            auto const& live = mReplayPlayer->getArmor(HudArmorSlots[index]);
            if (!sameHudStack(live, mirror.writtenArmor[index])) mirror.savedArmor[index] = live;
        }
        auto const& offhand = mReplayPlayer->getOffhandSlot();
        if (!sameHudStack(offhand, mirror.writtenOffhand)) mirror.savedOffhand = offhand;
        int const selected = mReplayPlayer->getSelectedItemSlot();
        if (selected != mirror.writtenSelected) mirror.savedSelected = selected;
    }

    // A remote player's own inventory only ever holds what the vanilla handler put there, and its selected slot stays
    // 0, so the hotbar is rebuilt from the recorded MobEquipment slots. The held item is always the latest truth.
    // Rewriting an unchanged slot every tick resets the slot's render state and makes the hotbar flicker.
    bool const          force   = std::exchange(mirror.forceWrite, false);
    auto const          tracked = gReplayHotbars.find(subject.getRuntimeID().rawID);
    ReplayHotbar const* hotbar  = tracked == gReplayHotbars.end() ? nullptr : &tracked->second;
    int const           selected =
        std::clamp(hotbar && hotbar->selected >= 0 ? hotbar->selected : subject.getSelectedItemSlot(), 0, 8);
    auto& subjectInventory = subject.getInventory();
    for (int slot = 0; slot < 9; ++slot) {
        ItemStack item = subjectInventory.getItem(slot);
        if (item.isNull() && hotbar) item = hotbar->items[static_cast<size_t>(slot)];
        if (slot == selected) item = subject.getCarriedItem();
        if (force || !sameHudStack(item, inventory.getItem(slot))) inventory.setItem(slot, item);
        mirror.writtenHotbar[static_cast<size_t>(slot)] = item;
    }
    for (size_t index = 0; index < HudArmorSlots.size(); ++index) {
        ItemStack item = subject.getArmor(HudArmorSlots[index]);
        if (force || !sameHudStack(item, mReplayPlayer->getArmor(HudArmorSlots[index]))) {
            mReplayPlayer->setArmor(HudArmorSlots[index], item);
        }
        mirror.writtenArmor[index] = item;
    }
    ItemStack offhand = subject.getOffhandSlot();
    if (force || !sameHudStack(offhand, mReplayPlayer->getOffhandSlot())) mReplayPlayer->setOffhandSlot(offhand);
    mirror.writtenOffhand = offhand;
    if ((force || mReplayPlayer->getSelectedItemSlot() != selected) && mReplayPlayer->mInventory) {
        (void)mReplayPlayer->mInventory->selectSlot(selected, ContainerID::Inventory);
    }
    mirror.writtenSelected = selected;

    // Hearts, hunger and the experience bar are drawn from the observer's attributes.
    for (auto const* attribute : hudAttributes()) {
        auto const wanted = readHudAttribute(subject, *attribute);
        if (!wanted) continue;
        auto const shown = readHudAttribute(*mReplayPlayer, *attribute);
        if (!force && shown && shown->current == wanted->current && shown->max == wanted->max) continue;
        writeHudAttribute(*mReplayPlayer, *wanted);
    }
}

void ReplaySession::rebindReplaySubject() {
    CompatSnapshotGuard compatScope{*this};

    auto const loseSubject = [this](std::string const& missing) {
        visuals::setReplaySubject(std::nullopt);
        restoreObserverSkin();
        restoreFollowedPlayerHud();
        if (missing.empty() || mReplaySubjectGapChoice == missing) return;
        mReplaySubjectGapChoice = missing;
        getLogger().debug("replay subject pending choice={} reason=missing", missing);
    };
    if (!mReplayPlayer) {
        loseSubject("");
        return;
    }
    std::string const choice = replaySubjectChoice();
    ActorUniqueID     id;
    bool              recorder = false;
    std::string       name;
    std::string       uuid;
    auto const        entityRaw = parseEntityChoice(choice);
    if (choice.empty()) {
        if (!mRecordedLocalPlayerId) {
            loseSubject("");
            return;
        }
        id       = *mRecordedLocalPlayerId;
        recorder = true;
    } else if (entityRaw) {
        id = ActorUniqueID{*entityRaw};
    } else {
        std::lock_guard lock(mReplayPlayersMutex);
        auto const      it = mReplayPlayers.find(choice);
        if (it == mReplayPlayers.end()) {
            loseSubject(choice);
            return;
        }
        id       = it->second.id;
        recorder = it->second.recorder;
        name     = it->second.name;
        uuid     = it->first;
    }
    if (choice.empty()) {
        std::lock_guard lock(mReplayPlayersMutex);
        for (auto const& [playerUuid, record] : mReplayPlayers) {
            if (record.id != id) continue;
            name = record.name;
            uuid = playerUuid;
            break;
        }
    }
    // A followed entity that stays gone hands the view back to the recorder.
    auto const loseEntity = [&]() {
        loseSubject(choice);
        // A seek catch-up replays the entity's add later; only played ticks count toward the grace.
        if (mSeekTargetTick >= 0 || isSeekPending()) return;
        if (mReplaySubjectEntityMissingLastTick == mCurrentTick) return;
        mReplaySubjectEntityMissingLastTick = mCurrentTick;
        if (++mReplaySubjectEntityMissingTicks < EntitySubjectGraceTicks) return;
        getLogger().debug(
            "replay subject entity gone choice={} tick={} missingTicks={} fallback=recorder",
            choice,
            mCurrentTick,
            mReplaySubjectEntityMissingTicks
        );
        setReplaySubjectChoice({});
    };
    Actor* actor = mReplayPlayer->getLevel().fetchEntity(id, false);
    if (!actor || actor == mReplayPlayer
        || (entityRaw && (actor->mRemoved || (actor->hasCategory(ActorCategory::Mob) && !actor->isAlive())))) {
        if (entityRaw) loseEntity();
        else loseSubject(choice);
        return;
    }
    auto const renderKey = replayEntityRenderKey(actor->getLevel(), id);
    if (!renderKey) {
        if (entityRaw) loseEntity();
        else loseSubject(choice);
        return;
    }
    mReplaySubjectEntityMissingTicks    = 0;
    mReplaySubjectEntityMissingLastTick = -1;
    if (!mEntityRenderKeys.contains(id)) {
        auto const pose = replayRenderPose(*actor);
        mEntityRenderKeys.insert_or_assign(id, *renderKey);
        visuals::queueReplayEntityPose(*renderKey, pose, pose);
    }
    bool const  player    = actor->isPlayer();
    float const eyeHeight = player ? 0.0f : entityEyeHeight(*actor);
    bool const  changed   = !visuals::isReplaySubject(*renderKey) || visuals::isReplaySubjectRecorder() != recorder
                      || visuals::isReplaySubjectPlayer() != player;
    visuals::setReplaySubjectRecorder(recorder);
    visuals::setReplaySubjectEntity(player, eyeHeight);
    visuals::setReplaySubject(*renderKey);
    mReplaySubjectGapChoice.clear();
    if (!changed) return;
    if (!player) {
        if (name.empty()) name = plainNameTag(actor->getNameTag());
        getLogger().debug(
            "replay subject bound entity={} type={} name={} eyeHeight={:.2f}",
            id.rawID,
            actor->getTypeName(),
            name,
            eyeHeight
        );
    } else {
        getLogger().debug("replay subject bound recorder={} name={} uuid={}", recorder, name, uuid);
    }
    bool applied = false;
    if (actor->isPlayer()) {
        auto& subject = static_cast<Player&>(*actor);
        if (auto const& subjectSkin = subject.mSkin; subjectSkin && subjectSkin->mSkinImpl) {
            // Prefer the live actor skin over the player list entry: ClientSkinSystem rebuilds persona skins with a
            // session-local id and registers the renderer under the actor's rebuilt skin, not the recorded list entry.
            applyObserverSkin(*subjectSkin);
            getLogger().debug("replay observer skin applied from actor name={} uuid={}", name, uuid);
            applied = true;
        } else {
            auto const& entries = subject.getLevel().getPlayerList();
            auto const  entry   = entries.find(subject.getUuid());
            if (entry != entries.end() && entry->second.mSkin->mSkinImpl) {
                applyObserverSkin(*entry->second.mSkin);
                getLogger().debug("replay observer skin applied name={} uuid={}", name, uuid);
                applied = true;
            }
        }
    }
    if (!applied) restoreObserverSkin();
    updateReplaySubjectPosture(true);
}

void ReplaySession::updateReplaySubjectPosture(bool snap) {
    if (!mReplayPlayer || !visuals::hasReplaySubject()) return;
    auto const resolved = resolveReplaySubjectId(replaySubjectChoice());
    if (!resolved) return;
    ActorUniqueID const id    = *resolved;
    Actor*              actor = mReplayPlayer->getLevel().fetchEntity(id, false);
    if (!actor || actor == mReplayPlayer) return;
    // A growing baby or a resized slime changes its eyes; players use the recorded or measured offsets instead.
    if (!actor->isPlayer()) visuals::setReplaySubjectEntity(false, entityEyeHeight(*actor));
    visuals::noteReplaySubjectPosture(
        mCurrentTick,
        snap,
        visuals::ReplaySubjectPosture{
            actor->getStatusFlag(ActorFlags::Sneaking),
            actor->getStatusFlag(ActorFlags::Swimming),
            actor->getStatusFlag(ActorFlags::Crawling),
            actor->getStatusFlag(ActorFlags::Gliding),
            actor->getStatusFlag(ActorFlags::Sleeping),
            actor->isSleeping(),
        }
    );
}

// A snapshot wipes every player, and the chosen one may spawn a tick later or be absent from that snapshot.
void ReplaySession::refreshReplaySubjectBinding() {
    if (!mReplayPlayer || pendingReplayDimension() || mDimensionTransition.pendingSnapshotApply()
        || chunkInjectionHoldsReplay())
        return;
    if (visuals::hasReplaySubject()) {
        mReplaySubjectGapChoice.clear();
        return;
    }
    rebindReplaySubject();
}

// Teleports the viewer to the local player: a pending request lands once, following repeats per frame.
bool ReplaySession::updateSubjectFollow() {
    // Player input owns the camera, and a started export drives it from the export timeline.
    bool const exporting = mExportTimelinePhase != ReplayExportTimelinePhase::Inactive;
    if (isFollowingRecordedPlayer() && (editor::input::isGameInputCaptured() || exporting)) {
        setFollowRecordedPlayer(false);
    }
    bool const following = !exporting && isFollowViewActive();
    if (exporting) mTeleportToSubjectPending = false;
    if (!following && !mTeleportToSubjectPending) return false;

    if (!mNetworkHandler || !isReplayWorldReady() || mDimensionTransition.pendingSnapshotApply() || isSeekPending())
        return following;

    auto const sampled = sampleSubjectFollowState();
    if (!sampled) return following;
    auto const& state   = *sampled;
    bool const  oneShot = std::exchange(mTeleportToSubjectPending, false);
    if (oneShot && !following) {
        auto const landed = freeCameraSubjectPose(*mReplayPlayer, state);
        parkObserverAtPose(landed);
        getLogger().debug(
            "Observer teleported to the recorded player at tick {} ({:.2f}, {:.2f}, {:.2f})",
            mCurrentTick,
            landed.x,
            landed.y,
            landed.z
        );
        return false;
    }

    Vec3 const     feetPosition{state.x, state.y, state.z};
    Vec2 const     rotation{state.pitch, state.yaw};
    ChunkPos const chunk{feetPosition.x, feetPosition.z};
    bool const serverSyncNeeded = oneShot || !mLastObserverServerSyncChunk || mLastObserverServerSyncChunk->x != chunk.x
                               || mLastObserverServerSyncChunk->z != chunk.z;
    forceFirstPersonCamera();
    teleportReplayPlayer(feetPosition, rotation);
    cancelNativeMovementInterpolation(*mReplayPlayer, feetPosition, rotation, rotation.y);
    if (serverSyncNeeded) syncObserverServerPosition(feetPosition, rotation);
    return true;
}

std::optional<keyframe::CameraRenderState>
ReplaySession::sampleSubjectFollowState(std::optional<visuals::ReplaySampleTime> sampleTimeOverride) const {
    // The entity pose trails the camera by one tick; the camera time covers tick 0.
    auto time = sampleTimeOverride;
    if (!time) time = getEntityRenderSampleTime();
    if (!time) time = getCameraRenderSampleTime();
    if (!time) return std::nullopt;
    auto const pose = visuals::sampleReplaySubjectPose(*time);
    if (!pose) return std::nullopt;
    auto const& position = pose->position;
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)
        || !std::isfinite(pose->yaw) || !std::isfinite(pose->pitch)
        || (position.x == 0.0f && position.y == 0.0f && position.z == 0.0f)) {
        return std::nullopt;
    }
    // The recorded player's position is already its eye position; the recorded FOV carries the spyglass zoom.
    auto const fov = visuals::sampleReplaySubjectFov(*time);
    // The hand and vignette hooks read the sleep state sampled here.
    (void)visuals::sampleReplaySubjectViewWeight(*time);
    return keyframe::CameraRenderState{
        position.x,
        position.y,
        position.z,
        pose->yaw,
        pose->pitch,
        0.0f,
        fov && *fov > 1.0f && *fov < 179.0f ? *fov : 70.0f,
    };
}

// Server corrections land during the client update, after the previous frame's pin; pin again right before drawing.
std::optional<keyframe::CameraRenderState>
ReplaySession::pinFollowObserverForRender(std::optional<visuals::ReplaySampleTime> sampleTimeOverride) {
    if (!isFollowViewActive() || !mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler
        || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive || pendingReplayDimension()) {
        mFollowHeldPose.reset();
        return std::nullopt;
    }
    // The tick stops while chunks or a snapshot stream in, but frames keep coming: keep the last pose.
    if (!isReplayWorldReady() || mDimensionTransition.pendingSnapshotApply() || isSeekPending()) return mFollowHeldPose;

    auto state = sampleSubjectFollowState(sampleTimeOverride);
    if (!state) return mFollowHeldPose;
    cancelNativeMovementInterpolation(
        *mReplayPlayer,
        Vec3{state->x, state->y, state->z},
        Vec2{state->pitch, state->yaw},
        state->yaw
    );
    // The observer stays on the eyes so chunks and the server copy follow; only the drawn camera orbits around it.
    // The sample above refreshed the sleep weight, so a subject in bed already reads as first person here.
    if (isFollowViewThirdPerson() && visuals::isReplaySubjectThirdPerson()) {
        if (isFollowingRecordedPlayer()) {
            ThirdPersonOrbitState orbit;
            {
                std::lock_guard lock(mThirdPersonOrbitMutex);
                if (!mThirdPersonOrbit.initialized) {
                    mThirdPersonOrbit.yaw         = state->yaw;
                    mThirdPersonOrbit.pitch       = std::clamp(state->pitch, -89.0f, 89.0f);
                    mThirdPersonOrbit.distance    = 4.0f;
                    mThirdPersonOrbit.offset      = {0.0f, 0.0f, 0.0f};
                    mThirdPersonOrbit.initialized = true;
                }
                orbit = mThirdPersonOrbit;
            }
            float const fov       = state->fov > 0.0f ? state->fov : 70.0f;
            auto const  orbitPose = keyframe::computeCustomThirdPersonPose(
                *state,
                orbit.offset,
                orbit.distance,
                orbit.yaw,
                orbit.pitch,
                0.0f,
                fov,
                false
            );
            auto const clipped =
                clipCameraRay(orbitPose.anchor, {orbitPose.camera.x, orbitPose.camera.y, orbitPose.camera.z});
            state->x     = clipped.x;
            state->y     = clipped.y;
            state->z     = clipped.z;
            state->yaw   = orbitPose.camera.yaw;
            state->pitch = orbitPose.camera.pitch;
            state->fov   = orbitPose.camera.fov;
        } else {
            state = thirdPersonFollowPose(*mReplayPlayer, *state);
        }
    }
    mFollowHeldPose = state;
    return state;
}

void ReplaySession::teleportReplayPlayer(Vec3 const& feetPosition, Vec2 const& rotation) {
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler) return;
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
    if (!packet || !packet->mHandler) return;
    auto& move          = static_cast<MovePlayerPacket&>(*packet);
    move.mPlayerID      = mReplayPlayer->getRuntimeID();
    move.mPos           = feetPosition;
    move.mRot           = rotation;
    move.mYHeadRot      = rotation.y;
    move.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
    setMovePlayerTeleportData(move);
    // The spectator observer flies with noclip, so setting on-ground leaves ground friction stuck on it.
    move.mOnGround = false;
    mInjectingPacket.store(packet.get(), std::memory_order_release);
    InjectionReset reset{mInjectingPacket};
    packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    mObserverServerPositionDirty = true;
}

void ReplaySession::syncObserverServerPosition(Vec3 const& feetPosition, Vec2 const& rotation) {
    if (!mReplayPlayer || !mReplayWorldJoined || pendingReplayDimension()) return;
    mLastObserverServerSyncChunk   = ChunkPos{feetPosition.x, feetPosition.z};
    auto const playerUuid          = mReplayPlayer->getUuid();
    auto const replayLevelId       = mReplayLevelId;
    auto const dimension           = mReplayPlayer->getDimensionId();
    auto const syncEpoch           = mObserverServerSyncEpoch.load(std::memory_order_acquire);
    auto*      syncEpochCounter    = &mObserverServerSyncEpoch;
    auto const syncSequence        = mObserverServerSyncSequence.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto*      syncSequenceCounter = &mObserverServerSyncSequence;
    Vec3 const serverPosition{feetPosition.x, feetPosition.y - kServerEyeHeight, feetPosition.z};
    mObserverServerPositionDirty = false;
    allowServerSubTicks(2);
    ll::thread::ServerThreadExecutor::getDefault().execute([playerUuid,
                                                            replayLevelId,
                                                            serverPosition,
                                                            rotation,
                                                            dimension,
                                                            syncEpoch,
                                                            syncEpochCounter,
                                                            syncSequence,
                                                            syncSequenceCounter] {
        if (syncEpochCounter->load(std::memory_order_acquire) != syncEpoch
            || syncSequenceCounter->load(std::memory_order_acquire) != syncSequence) {
            return;
        }
        auto level = playback::game::serverLevel();
        if (!level || level->getLevelId() != replayLevelId) return;
        auto* player = level->getPlayer(playerUuid);
        if (!player) return;
        if (syncEpochCounter->load(std::memory_order_acquire) != syncEpoch
            || syncSequenceCounter->load(std::memory_order_acquire) != syncSequence) {
            return;
        }
        player->teleport(serverPosition, dimension, rotation);
    });
}

void ReplaySession::updateObserverPreview() {
    if (!mReplayPlayer || !mReplayWorldJoined) return;
    CompatSnapshotGuard compatScope{*this};
    updatePreviewShot();
    if (updateSubjectFollow()) {
        mPendingObserverPark.reset();
        return;
    }
    parkObserverAfterFollow();
    if (mPendingObserverPark && mNetworkHandler && isReplayWorldReady() && !mDimensionTransition.pendingSnapshotApply()
        && !isSeekPending() && !pendingReplayDimension()
        && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) {
        auto const pose = *std::exchange(mPendingObserverPark, std::nullopt);
        parkObserverAtPose(pose);
        return;
    }
    if (mIsPaused) {
        if (!pendingReplayDimension()) updatePausedObserverPreview();
        return;
    }
    if (pendingReplayDimension()) return;
    if (!mNetworkHandler) return;
    if (!keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview)) {
        releasePreviewObserver();
        return;
    }
    auto const time = getCameraRenderSampleTime();
    if (!time) return;
    // Republishing (a track was toggled or edited) invalidates the cached pose, unlike merely leaving the range.
    auto const timelineGeneration = keyframe::previewTimelineGeneration();
    if (mObserverPreviewGeneration != timelineGeneration) {
        mObserverPreviewGeneration = timelineGeneration;
        releasePreviewObserver();
    }

    auto const sample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Preview, *time);
    if (!sample) {
        // Leaving the range: pin the observer and server to the last in-range pose.
        releasePreviewObserver();
        return;
    }
    mObserverPreviewInRange = true;

    // First-person spectator: camera sits at the feet, so the pose is the feet position.
    Vec3 const feetPosition{sample->state.x, sample->state.y, sample->state.z};
    Vec2 const rotation{sample->state.pitch, sample->state.yaw};
    mLastObserverPreviewFeet     = feetPosition;
    mLastObserverPreviewRotation = rotation;
    moveObserverTo(feetPosition, rotation);
}

void ReplaySession::moveObserverTo(Vec3 const& feetPosition, Vec2 const& rotation) {
    forceFirstPersonCamera();
    ChunkPos const cameraChunk{feetPosition.x, feetPosition.z};
    bool const     serverSyncNeeded = !mLastObserverServerSyncChunk || mLastObserverServerSyncChunk->x != cameraChunk.x
                               || mLastObserverServerSyncChunk->z != cameraChunk.z;
    teleportReplayPlayer(feetPosition, rotation);
    cancelNativeMovementInterpolation(*mReplayPlayer, feetPosition, rotation, rotation.y);
    if (serverSyncNeeded) syncObserverServerPosition(feetPosition, rotation);
}

void ReplaySession::syncPreviewObserverForTick(int targetTick, bool onlyIfMoved) {
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive || !mReplayPlayer || !mReplayWorldJoined
        || !mNetworkHandler || pendingReplayDimension()) {
        return;
    }
    if (isFollowViewActive() || editor::input::isGameInputCaptured()) return;
    auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Preview);
    if (!timeline) return;

    auto const moveIfNeeded = [&](Vec3 const& feetPosition, Vec2 const& rotation) {
        if (onlyIfMoved && mReplayPlayer->getPosition().distanceToSqr(feetPosition) <= 1e-4f) return;
        moveObserverTo(feetPosition, rotation);
    };

    auto const sampleTime = visuals::ReplaySampleTime::fromPreview(targetTick, 0.0f);
    if (sampleTime) {
        if (auto const sample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Preview, *sampleTime)) {
            moveIfNeeded(
                Vec3{sample->state.x, sample->state.y, sample->state.z},
                Vec2{sample->state.pitch, sample->state.yaw}
            );
            return;
        }
    }

    auto const shot = timeline->shotAt(targetTick);
    if (!shot || shot.isEvaluatorDriven()) return;
    auto const id = resolveReplaySubjectId(shot.subject);
    if (!id) return;
    auto* actor = mReplayPlayer->getLevel().fetchEntity(*id, false);
    if (!actor || actor == mReplayPlayer) return;
    moveIfNeeded(actor->getPosition(), actor->getRotation());
}

void ReplaySession::syncSeekObserver() {
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler || pendingReplayDimension()) return;
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) {
        if (!mExportCameraViewpoint) return;
        Vec3 const target{mExportCameraViewpoint->x, mExportCameraViewpoint->y, mExportCameraViewpoint->z};
        if (mReplayPlayer->getPosition().distanceToSqr(target) > 1e-4f) {
            updateExportObserver(*mExportCameraViewpoint);
        }
        return;
    }
    syncPreviewObserverForTick(mPreviewPlayheadTick, true);
}

} // namespace playback::replay
