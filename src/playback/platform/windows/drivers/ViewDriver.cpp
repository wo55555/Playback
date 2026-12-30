#include "playback/platform/windows/abi/OptionsAbiCompat.h"

#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/particle/ParticleEngine.h"
#include "mc/client/particlesystem/particle/ParticleSystemEngine.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/ecs/gamerefs_entity/GameRefsEntity.h"
#include "mc/deps/ecs/strict/StrictEntityContext.h"
#include "mc/deps/minecraft_camera/CameraRegistry.h"
#include "mc/deps/minecraft_camera/components/ActiveCameraComponent.h"
#include "mc/deps/minecraft_camera/components/CameraComponent.h"
#include "mc/deps/minecraft_camera/components/RenderCameraComponent.h"
#include "mc/deps/vanilla_components/StateVectorComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/DynamicRenderOffsetComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/MovementWasCorrectedComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/SynchedActorDataComponent.h"
#include "mc/platform/UUID.h"
#include "mc/world/actor/ActorDataIDs.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/actor/DataItem.h"
#include "mc/world/actor/SynchedActorData.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/dimension/Dimension.h"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/replay/ObserverStateLease.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayEnvironmentState.h"
#include "playback/core/replay/ReplayHandPolicy.h"
#include "playback/core/ui/PointerOwnership.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "playback/platform/windows/game/compat/McSdkCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/platform/windows/mc/WindowsFollowedHudMirror.h"
#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"
#include "playback/platform/windows/visuals/ReplayHudHooks.h"
#include "playback/state/EditorContext.h"
#include "playback/visuals/ClientCameraCapture.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvState.h"
#include <glm/gtc/quaternion.hpp>

#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/shared_types/legacy/actor/ActorLocation.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/entity/components/AttributesComponent.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/player/Inventory.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/actor/player/PlayerInventory.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/attribute/Attribute.h"
#include "mc/world/attribute/AttributeData.h"
#include "mc/world/attribute/AttributeInstance.h"
#include "mc/world/attribute/AttributeInstanceRef.h"
#include "mc/world/attribute/AttributeModificationContext.h"
#include "mc/world/attribute/BaseAttributeMap.h"
#include "mc/world/attribute/SharedAttributes.h"
#include "mc/world/item/SaveContextFactory.h"
#include "mc/world/level/GameType.h"
#include "mc/world/level/Level.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace playback::game {
namespace native {
uint64_t cancelServerObserver(Context& c);

core::replay::HudItemFingerprint hudItemFingerprint(::ItemStack const& item) {
    using core::replay::HudItemFingerprint;
    using core::replay::HudItemFingerprintKind;
    if (item.isNull() || !static_cast<bool>(item) || item.mCount == 0) {
        return {HudItemFingerprintKind::Air, {}};
    }
    auto saveContext = SaveContextFactory::createCloneSaveContext();
    if (!saveContext) return {HudItemFingerprintKind::Unknown, {}};
    auto tag = item.save(*saveContext);
    if (!tag) return {HudItemFingerprintKind::Unknown, {}};
    auto bytes = tag->toBinaryNbt(true);
    if (bytes.empty()) return {HudItemFingerprintKind::Unknown, {}};
    return {HudItemFingerprintKind::ValidItem, std::move(bytes)};
}

namespace {
using namespace platform::windows::replay;
using core::replay::ObserverHudAttributeWriteMode;
using core::replay::ObserverHudStep;
using ArmorSlot = SharedTypes::Legacy::ArmorSlot;
constexpr std::array HudArmorSlots{ArmorSlot::Head, ArmorSlot::Torso, ArmorSlot::Legs, ArmorSlot::Feet};
bool                 isEmptyHudStack(ItemStack const& item) {
    return item.isNull() || !static_cast<bool>(item) || item.mCount == 0;
}
bool sameHudStack(ItemStack const& left, ItemStack const& right) {
    bool const leftEmpty  = isEmptyHudStack(left);
    bool const rightEmpty = isEmptyHudStack(right);
    if (leftEmpty || rightEmpty) return leftEmpty && rightEmpty;
    return left.getId() == right.getId() && left.hasSameAuxValue(right) && left.mCount == right.mCount
        && left.hasSameUserData(right);
}
core::replay::HudItemFingerprint slotLiveFingerprint(
    core::replay::HudSlotMirrorState const& slotState, ItemStack const& writtenStack, ItemStack const& live
) {
    if (slotState.dirty && slotState.written.isKnown() && sameHudStack(live, writtenStack)) {
        return slotState.written;
    }
    return hudItemFingerprint(live);
}
core::replay::HudItemFingerprint slotTargetFingerprint(
    core::replay::HudSlotMirrorState const& slotState, ItemStack const& writtenStack, ItemStack const& target
) {
    if (slotState.dirty && slotState.written.isKnown() && sameHudStack(target, writtenStack)) {
        return slotState.written;
    }
    return hudItemFingerprint(target);
}
core::replay::HudItemFingerprint slotBaselineFingerprint(
    core::replay::HudSlotMirrorState const& slotState, ItemStack const& savedStack, ItemStack const& live
) {
    if (slotState.hasBaseline && slotState.baseline.isKnown() && sameHudStack(live, savedStack)) {
        return slotState.baseline;
    }
    return hudItemFingerprint(live);
}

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

template <class PlayerT>
BaseAttributeMap* mutableAttributesOf(PlayerT& observer) {
    if constexpr (requires { static_cast<BaseAttributeMap*>(observer.getAttributes().get()); }) {
        return observer.getAttributes().get();
    } else {
        auto* component = observer.getEntityContext().template tryGetComponent<AttributesComponent>().as_ptr();
        return component ? &*component->mAttributes : nullptr;
    }
}

template <class MapT>
AttributeInstanceRef mutableAttributeInstance(MapT& attributes, Attribute const& attribute) {
    if constexpr (requires { attributes.getMutableInstance(attribute); }) {
        return attributes.getMutableInstance(attribute);
    } else if constexpr (requires { attributes.getMutableInstance(*attribute.mName); }) {
        return attributes.getMutableInstance(*attribute.mName);
    } else {
        return attributes.getMutableInstance(attribute.mIDValue);
    }
}

template <class MapT>
void notifyAttributeModified(MapT& attributes, AttributeInstance& instance) {
    if constexpr (requires { attributes.mOnAttributeModified.get(); }) {
        if (auto const onModified = attributes.mOnAttributeModified.get()) (attributes.*onModified)(instance);
    } else if constexpr (requires { attributes.mOnAttributeModified; }) {
        if (auto const onModified = attributes.mOnAttributeModified) (attributes.*onModified)(instance);
    }
}

bool sameHudAttribute(
    Player& observer, FollowedHudMirror::SavedAttribute const& value, ObserverHudAttributeWriteMode mode
) {
    auto const& attribute = Attribute::getByName(value.name);
    if (*attribute.mName != value.name) return true;
    auto const* current = game::compat::findActorAttributeInstance(observer, attribute);
    if (!current) return true;
    bool const  isHealth = value.name == *SharedAttributes::HEALTH().mName;
    float const target   = core::replay::clampObserverHudAttributeValue(isHealth, value.current, mode);
    return current->mCurrentValue == target && current->mCurrentMinValue == value.min
        && current->mCurrentMaxValue == value.max && current->mDefaultValue == value.defaultValue
        && current->mDefaultMinValue == value.defaultMin && current->mDefaultMaxValue == value.defaultMax;
}

void writeHudAttribute(
    Player& observer, FollowedHudMirror::SavedAttribute const& value, ObserverHudAttributeWriteMode mode
) {
    auto const& attribute = Attribute::getByName(value.name);
    if (*attribute.mName != value.name) return;
    auto* attributes = mutableAttributesOf(observer);
    if (!attributes) return;
    auto instance = mutableAttributeInstance(*attributes, attribute);
    if (!game::compat::isValidAttributeInstance(instance.mPtr)) return;

    // Keep the observer's modifiers while replacing the subject's HUD values.
    bool const    isHealth = value.name == *SharedAttributes::HEALTH().mName;
    AttributeData data{*instance.mPtr};
    data.mCurrentValue    = core::replay::clampObserverHudAttributeValue(isHealth, value.current, mode);
    data.mMinValue        = value.min;
    data.mMaxValue        = value.max;
    data.mDefaultValue    = value.defaultValue;
    data.mDefaultMinValue = value.defaultMin;
    data.mDefaultMaxValue = value.defaultMax;

    // The spectator health delegate can reject decreases during updateAttribute.
    if (std::isfinite(data.mCurrentValue)) instance.mPtr->mCurrentValue = data.mCurrentValue;
    AttributeModificationContext context{};
    context.mAttributeMap = attributes;
    BaseAttributeMap::updateAttribute(data, instance, context);
    auto const low  = std::min<float>(instance.mPtr->mCurrentMinValue, instance.mPtr->mCurrentMaxValue);
    auto const high = std::max<float>(instance.mPtr->mCurrentMinValue, instance.mPtr->mCurrentMaxValue);
    if (!std::isfinite(data.mCurrentValue) || !std::isfinite(low) || !std::isfinite(high)) return;
    auto const clamped = std::clamp<float>(data.mCurrentValue, low, high);
    if (instance.mPtr->mCurrentValue != clamped) {
        instance.mPtr->mCurrentValue = clamped;
        notifyAttributeModified(*attributes, *instance.mPtr);
    }
}

void syncHotbar(
    Player& observer, Player& subject, ReplayHotbarStore const& hotbars, FollowedHudMirror& mirror, int selected
) {
    using core::replay::ReplayHotbarItemSource;
    ReplayHotbar const* hotbar           = hotbars.cache.find(subject.getRuntimeID().rawID);
    auto&               inventory        = observer.getInventory();
    auto&               subjectInventory = subject.getInventory();
    int const           liveSelected     = observer.getSelectedItemSlot();
    mirror.state.hotbarMirrored          = true;
    for (int slot = 0; slot < core::replay::kHotbarSlotCount; ++slot) {
        auto const  index     = static_cast<size_t>(slot);
        auto&       slotState = mirror.state.hotbar[index];
        auto const& live      = inventory.getItem(slot);
        auto const  liveFp    = slotLiveFingerprint(slotState, mirror.writtenHotbar[index], live);
        // Remote inventories may be incomplete. Equipment packets fill gaps; the held item wins.
        ItemStack item = subjectInventory.getItem(slot);
        switch (core::replay::resolveReplayHotbarItemSource(slot == selected, isEmptyHudStack(item), hotbar != nullptr)) {
        case ReplayHotbarItemSource::RemoteInventory:
            break;
        case ReplayHotbarItemSource::EquipmentCache:
            item = hotbar->items[index];
            break;
        case ReplayHotbarItemSource::HeldItem:
            item = subject.getCarriedItem();
            break;
        }
        auto const targetFp = slotTargetFingerprint(slotState, mirror.writtenHotbar[index], item);
        if (!targetFp.isKnown()) continue;
        if (!core::replay::shouldWriteSlot(slotState, liveFp, targetFp, mirror.state.forceWrite)) {
            if (slotState.dirty && liveFp.isKnown()) {
                mirror.writtenHotbar[index] = live;
                slotState.written           = liveFp;
            }
            continue;
        }
        if (core::replay::shouldRefreshBaselineOnExternalChange(slotState, liveFp)) {
            mirror.savedHotbar[index] = live;
            slotState.baseline        = liveFp;
            slotState.hasBaseline     = true;
        } else if (!core::replay::hasRestorableBaseline(slotState)) {
            continue;
        }
        inventory.setItem(slot, item);
        mirror.writtenHotbar[index] = item;
        core::replay::recordSlotWrite(slotState, targetFp);
    }
    if (mirror.state.selection.shouldWrite(liveSelected, selected, mirror.state.forceWrite) && observer.mInventory) {
        (void)observer.mInventory->selectSlot(selected, ContainerID::Inventory);
        mirror.state.selection.recordWrite(liveSelected, selected);
    } else if (!mirror.state.selection.dirty && core::replay::isValidHotbarSlot(liveSelected)
               && liveSelected == selected) {
        mirror.state.selection.baseline    = liveSelected;
        mirror.state.selection.hasBaseline = true;
    }
}

void syncArmor(Player& observer, Player& subject, FollowedHudMirror& mirror) {
    bool const forceWrite = mirror.state.forceWrite;
    for (size_t i = 0; i < HudArmorSlots.size(); ++i) {
        auto const slot      = HudArmorSlots[i];
        auto&      slotState = mirror.state.armor[i];
        auto const live      = observer.getArmor(slot);
        auto const target    = subject.getArmor(slot);
        auto const liveFp    = slotLiveFingerprint(slotState, mirror.writtenArmor[i], live);
        auto const targetFp  = slotTargetFingerprint(slotState, mirror.writtenArmor[i], target);
        if (!targetFp.isKnown()) continue;
        if (!core::replay::shouldWriteSlot(slotState, liveFp, targetFp, forceWrite)) {
            if (slotState.dirty && liveFp.isKnown()) {
                mirror.writtenArmor[i] = live;
                slotState.written      = liveFp;
            }
            continue;
        }
        if (core::replay::shouldRefreshBaselineOnExternalChange(slotState, liveFp)) {
            mirror.savedArmor[i]  = live;
            slotState.baseline    = liveFp;
            slotState.hasBaseline = true;
        } else if (!core::replay::hasRestorableBaseline(slotState)) {
            continue;
        }
        observer.setArmor(slot, target);
        mirror.writtenArmor[i] = target;
        core::replay::recordSlotWrite(slotState, targetFp);
    }
}

void syncOffhand(Player& observer, Player& subject, FollowedHudMirror& mirror) {
    auto&      slotState = mirror.state.offhand;
    auto const live      = observer.getOffhandSlot();
    auto const target    = subject.getOffhandSlot();
    auto const liveFp    = slotLiveFingerprint(slotState, mirror.writtenOffhand, live);
    auto const targetFp  = slotTargetFingerprint(slotState, mirror.writtenOffhand, target);
    if (!targetFp.isKnown()) return;
    if (!core::replay::shouldWriteSlot(slotState, liveFp, targetFp, mirror.state.forceWrite)) {
        if (slotState.dirty && liveFp.isKnown()) {
            mirror.writtenOffhand = live;
            slotState.written     = liveFp;
        }
        return;
    }
    if (core::replay::shouldRefreshBaselineOnExternalChange(slotState, liveFp)) {
        mirror.savedOffhand   = live;
        slotState.baseline    = liveFp;
        slotState.hasBaseline = true;
    } else if (!core::replay::hasRestorableBaseline(slotState)) {
        return;
    }
    observer.setOffhandSlot(target);
    mirror.writtenOffhand = target;
    core::replay::recordSlotWrite(slotState, targetFp);
}
bool validateAndClampCameraPose(CameraPose& p) {
    auto const pitch = core::camera::validateCameraPitch(p.pitch);
    if (!pitch || !p.valid || !finite(p.position) || !std::isfinite(p.roll) || !std::isfinite(p.yaw)
        || !core::camera::isValidCameraFov(p.fov))
        return false;
    p.pitch = *pitch;
    return true;
}

core::replay::ObserverOwnerIdentity currentOwner(Context const& c, LocalPlayer* player) {
    if (!player || &player->getLevel() != c.levelIdentity) return {};
    auto const g = c.session.guard; // Only refresh() on the owner thread publishes a new guard.
    auto&      p = *player;
    if (compat::dimensionIdValue(p.getDimensionId()) != g.dimensionId) return {};
    return {
        .sessionId      = g.sessionId,
        .dimensionId    = g.dimensionId,
        .localRuntimeId = static_cast<uint64_t>(p.getRuntimeID().rawID),
        .playerToken    = reinterpret_cast<uintptr_t>(&p),
    };
}

// Keep the baseline owner in the context's callable even while a free camera has no component undo.
struct CameraRestore {
    using Component = MinecraftCamera::CameraComponent;
    Context&                                     context;
    core::replay::ObserverOwnerIdentity           owner{};
    std::vector<std::function<void(Component*)>> undo;

    void operator()() {
        auto pending = std::exchange(undo, {});
        if (pending.empty() || !owner.matches(currentOwner(context, local()))) return;
        auto ci = clientInstance();
        if (!ci) return;
        auto reg = ci->getCameraRegistry();
        if (!reg) return;
        auto restore = [&](EntityContext& e) {
            auto* p = e.tryGetComponent<Component>().as_ptr();
            for (auto& f : pending) f(p);
        };
        if (auto& game = reg->mGameCamera.get()) restore(*game);
        for (auto& e : reg->mCameraEntities.get())
            if (e) restore(*e);
    }
};

bool cameraWrite(Context& c, CameraPose const& pose) {
    auto*      saved   = c.undoCamera.target<CameraRestore>();
    auto const current = currentOwner(c, local());
    if (!saved || !saved->owner.matches(current)) return false;
    auto registry = clientInstance()->getCameraRegistry();
    if (!registry) return false;
    using Component = MinecraftCamera::CameraComponent;
    std::vector<Component*> components;
    auto                    add = [&](EntityContext& e, bool game) {
        if (!game && !e.hasComponent<MinecraftCamera::ActiveCameraComponent>()
            && !e.hasComponent<MinecraftCamera::RenderCameraComponent>())
            return;
        auto* comp = e.tryGetComponent<Component>().as_ptr();
        if (comp && std::ranges::find(components, comp) == components.end()) components.push_back(comp);
    };
    if (auto& game = registry->mGameCamera.get()) add(*game, true);
    for (auto& e : registry->mCameraEntities.get())
        if (e) add(*e, false);
    if (components.empty()) return false;
    keyframe::CameraRenderState
              value{pose.position.x, pose.position.y, pose.position.z, pose.yaw, pose.pitch, pose.roll, pose.fov};
    auto      b = core::camera::basisFromState(value);
    glm::vec3 pos{value.x, value.y, value.z};
    auto      mat = core::camera::viewMatrix(pos, b);
    auto      rot = glm::normalize(glm::quat_cast(glm::mat3{b.right, b.up, -b.forward}));
    if (saved->undo.empty()) {
        for (auto* p : components)
            saved->undo.emplace_back([p,
                                      oldPos = p->mPosition.get(),
                                      oldRot = p->mOrientation.get(),
                                      oldMat = p->mSavedModelView->_m.get(),
                                      fov    = float(p->mFieldOfView)](Component* live) {
                if (live == p) {
                    live->mPosition           = oldPos;
                    live->mOrientation        = oldRot;
                    live->mSavedModelView->_m = oldMat;
                    live->mFieldOfView        = fov;
                }
            });
    }
    for (auto* p : components) {
        p->mPosition           = pos;
        p->mOrientation        = rot;
        p->mSavedModelView->_m = mat;
        p->mFieldOfView        = value.fov * core::camera::kRadiansPerDegree;
    }
    return true;
}
template <typename ActorT>
[[nodiscard]] ::Vec3 actorEyePosition(ActorT const& actor) {
    if constexpr (requires { actor.getEyePos(); }) {
        return actor.getEyePos();
    } else {
        return actor.getAttachPos(SharedTypes::Legacy::ActorLocation::Eyes);
    }
}
float entityEyeHeight(Actor const& actor) {
    float const eye = actorEyePosition(actor).y - actor.getPosition().y;
    if (core::replay::isCameraSubjectEyeHeightValid(eye)) return eye;
    auto const& box = actor.getAABB();
    return core::replay::resolveCameraSubjectEyeHeight(eye, box.max.y - box.min.y);
}

struct HudAir {
    short air, maxAir;
    bool  breathing;
};

// getShort is unavailable on 26.60. Borrow the typed slots only for the current HUD update.
struct HudAirSlots {
    short& air;
    short& maxAir;

    static std::optional<HudAirSlots> find(Player& player) {
        // Avoid tryGetComponent<SynchedActorDataComponent>(): on 26.10.14 SynchedActorData
        // omits a deleted copy-assignment declaration, so EnTT storage instantiation trips C2280.
        auto* component = static_cast<SynchedActorDataComponent*>(player.mEntityData->mData.get());
        if (!component) return std::nullopt;
        auto& items = component->mData->mItemsArray.get();
        auto  slot  = [&](ActorDataIDs key) -> short* {
            auto const i = static_cast<size_t>(key);
            if (i >= items.size() || !items[i] || items[i]->getId() != i) return nullptr;
            return items[i]->getData<short>().as_ptr();
        };
        auto* air    = slot(ActorDataIDs::AirSupply);
        auto* maxAir = slot(ActorDataIDs::AirSupplyMax);
        if (!air || !maxAir) return std::nullopt;
        return HudAirSlots{*air, *maxAir};
    }

    void apply(Player& player, HudAir value) const {
        air    = value.air;
        maxAir = value.maxAir;
        if (player.getStatusFlag(ActorFlags::Breathing) != value.breathing)
            compat::setActorStatusFlag(player, ActorFlags::Breathing, value.breathing);
    }
};

void resetHudGameType(LocalPlayer* player) {
    int const mode = player ? static_cast<int>(player->getPlayerGameType()) : -1;
    visuals::setReplayHudGameType(core::protocol::isExplicitPlayerGameType(mode) ? mode : -1);
}

struct MirrorRestore {
    Context&                           context;
    core::replay::ObserverOwnerIdentity owner{};
    int64_t                            subjectId;
    std::shared_ptr<FollowedHudMirror> hud;
    std::shared_ptr<SerializedSkinRef> skin;
    bool                               recorder{};
    core::replay::RecorderHotbarOverride selection;
    std::optional<HudAir>              savedAir;

    bool syncRecorderSelection(LocalPlayer& player, std::optional<int> slot, bool restoreWhenUnset = true) {
        return selection.sync(
            player.getSelectedItemSlot(),
            slot,
            [&](int target) {
                if (!player.mInventory) return false;
                (void)player.mInventory->selectSlot(target, ContainerID::Inventory);
                return player.getSelectedItemSlot() == target;
            },
            restoreWhenUnset
        );
    }

    void operator()(LocalPlayer& p) {
        auto const current = currentOwner(context, local());
        if (!owner.matches(current) || current.playerToken != reinterpret_cast<uintptr_t>(&p)) return;
        if (hud) hud->state.active = false;
        for (auto step : core::replay::kObserverHudRestoreOrder) {
            if (!hud && step != ObserverHudStep::Mode && step != ObserverHudStep::Skin) continue;
            switch (step) {
            case ObserverHudStep::Mode:
                resetHudGameType(&p);
                break;
            case ObserverHudStep::Air:
                if (savedAir) {
                    if (auto slots = HudAirSlots::find(p)) slots->apply(p, *savedAir);
                }
                break;
            case ObserverHudStep::HotbarAndSelection:
                if (recorder) {
                    (void)syncRecorderSelection(p, std::nullopt);
                } else {
                    auto& inventory = p.getInventory();
                    for (int i = 0; i < core::replay::kHotbarSlotCount; ++i) {
                        auto const index     = static_cast<size_t>(i);
                        auto&      slotState = hud->state.hotbar[index];
                        if (!slotState.dirty || !core::replay::hasRestorableBaseline(slotState)) continue;
                        auto const& live   = inventory.getItem(i);
                        auto const  liveFp = slotBaselineFingerprint(slotState, hud->savedHotbar[index], live);
                        if (core::replay::shouldRestoreSlot(slotState, liveFp)) {
                            inventory.setItem(i, hud->savedHotbar[index]);
                        }
                        core::replay::clearSlotDirty(slotState);
                        hud->writtenHotbar[index] = {};
                    }
                    if (p.mInventory && hud->state.selection.shouldRestore(p.getSelectedItemSlot())) {
                        (void)p.mInventory->selectSlot(hud->state.selection.baseline, ContainerID::Inventory);
                    }
                    hud->state.selection.clearDirty();
                }
                break;
            case ObserverHudStep::Offhand: {
                auto& slotState = hud->state.offhand;
                if (slotState.dirty && core::replay::hasRestorableBaseline(slotState)) {
                    auto const live   = p.getOffhandSlot();
                    auto const liveFp = slotBaselineFingerprint(slotState, hud->savedOffhand, live);
                    if (core::replay::shouldRestoreSlot(slotState, liveFp)) p.setOffhandSlot(hud->savedOffhand);
                    core::replay::clearSlotDirty(slotState);
                    hud->writtenOffhand = {};
                }
                break;
            }
            case ObserverHudStep::Armor: {
                bool canRestoreAllArmor = true;
                for (size_t i = 0; i < HudArmorSlots.size(); ++i) {
                    if (hud->state.armor[i].dirty && !core::replay::hasRestorableBaseline(hud->state.armor[i])) {
                        canRestoreAllArmor = false;
                        break;
                    }
                }
                if (canRestoreAllArmor) {
                    for (size_t i = 0; i < HudArmorSlots.size(); ++i) {
                        auto& slotState = hud->state.armor[i];
                        if (!slotState.dirty) continue;
                        auto const slot   = HudArmorSlots[i];
                        auto const live   = p.getArmor(slot);
                        auto const liveFp = slotBaselineFingerprint(slotState, hud->savedArmor[i], live);
                        if (core::replay::shouldRestoreSlot(slotState, liveFp)) p.setArmor(slot, hud->savedArmor[i]);
                        core::replay::clearSlotDirty(slotState);
                        hud->writtenArmor[i] = {};
                    }
                }
                break;
            }
            case ObserverHudStep::Attributes:
                for (auto const& attr : hud->savedAttributes)
                    if (!sameHudAttribute(p, attr, ObserverHudAttributeWriteMode::RestoreBaseline))
                        writeHudAttribute(p, attr, ObserverHudAttributeWriteMode::RestoreBaseline);
                break;
            case ObserverHudStep::Skin:
                if (skin && skin->mSkinImpl && (!p.mSkin || p.mSkin->mSkinImpl != skin->mSkinImpl)) {
                    p.updateSkin(*skin, static_cast<int>(p.getClientSubId()));
                    p.mFirstPersonAnimationComponent.reset();
                }
                break;
            }
        }
    }
};

bool ownsBaseline(Context const& c, core::replay::ObserverOwnerIdentity const& current) {
    auto const* camera = c.undoCamera.target<CameraRestore>();
    auto const* mirror = c.undoMirror.target<MirrorRestore>();
    if (!c.baseline || c.baseline->guard != c.session.guard || !camera || (c.undoMirror && !mirror)) return false;
    // The camera undo holds the Windows owner lease even when there is no HUD mirror.
    return !core::replay::shouldDiscardObserverBaseline({
        .livePlayerPresent       = current.valid(),
        .hasSavedPlayer          = mirror != nullptr,
        .savedPlayerTokenMatches = mirror && mirror->owner.playerToken == current.playerToken,
        .hasSavedHud             = mirror && mirror->hud,
        .savedHudLocalIdMatches  = mirror && mirror->owner.localRuntimeId == current.localRuntimeId,
        .leaseActive             = true,
        .leaseOwnerMatches       = camera->owner.matches(current) && (!mirror || mirror->owner.matches(current)),
    });
}

bool mirror(
    Context& c, ReplayHotbarStore& hotbars, LocalPlayer& observer, Player& subject, ObserverState const& state
) {
    auto const current = currentOwner(c, local());
    if (!ownsBaseline(c, current) || current.playerToken != reinterpret_cast<uintptr_t>(&observer)) return false;
    auto* saved = c.undoMirror.target<MirrorRestore>();
    if (!saved) {
        MirrorRestore restore{c, current, subject.getOrCreateUniqueID().rawID, {}, {}, state.followingRecorder};
        if (state.mirrorSkin && observer.mSkin) {
            restore.skin = std::make_shared<SerializedSkinRef>();
            *restore.skin = *observer.mSkin;
        }
        if (state.mirrorHud) {
            restore.hud       = std::make_shared<FollowedHudMirror>();
            auto& hud         = restore.hud;
            hud->state.active = !restore.recorder;
            if (!restore.recorder) {
                int const liveSelected = observer.getSelectedItemSlot();
                if (core::replay::isValidHotbarSlot(liveSelected)) {
                    hud->state.selection.baseline    = liveSelected;
                    hud->state.selection.hasBaseline = true;
                }
                auto& inventory = observer.getInventory();
                for (int i = 0; i < core::replay::kHotbarSlotCount; ++i) {
                    auto const  index = static_cast<size_t>(i);
                    auto const& item  = inventory.getItem(i);
                    auto        fp    = hudItemFingerprint(item);
                    if (fp.isKnown()) {
                        hud->savedHotbar[index]              = item;
                        hud->state.hotbar[index].baseline    = std::move(fp);
                        hud->state.hotbar[index].hasBaseline = true;
                    }
                }
            }
            for (size_t i = 0; i < HudArmorSlots.size(); ++i) {
                auto const item = observer.getArmor(HudArmorSlots[i]);
                auto       fp   = hudItemFingerprint(item);
                if (fp.isKnown()) {
                    hud->savedArmor[i]                = item;
                    hud->state.armor[i].baseline      = std::move(fp);
                    hud->state.armor[i].hasBaseline   = true;
                }
            }
            {
                auto const item = observer.getOffhandSlot();
                auto       fp   = hudItemFingerprint(item);
                if (fp.isKnown()) {
                    hud->savedOffhand              = item;
                    hud->state.offhand.baseline    = std::move(fp);
                    hud->state.offhand.hasBaseline = true;
                }
            }
            for (auto* attr : hudAttributes())
                if (auto value = readHudAttribute(observer, *attr)) hud->savedAttributes.push_back(*value);
            hud->state.forceWrite = true;
        }
        c.undoMirror = std::move(restore);
        saved = c.undoMirror.target<MirrorRestore>();
    }
    auto const& hud = saved->hud;
    for (auto step : core::replay::kObserverHudApplyOrder) {
        if (!hud && step != ObserverHudStep::Skin) continue;
        switch (step) {
        case ObserverHudStep::Mode:
            visuals::setReplayHudGameType(static_cast<int>(subject.getPlayerGameType()));
            break;
        case ObserverHudStep::Skin:
            // The subject can receive a new skin without changing identity or ending the mirror.
            if (saved->skin && observer.mSkin && subject.mSkin && subject.mSkin->mSkinImpl
                && observer.mSkin->mSkinImpl != subject.mSkin->mSkinImpl) {
                observer.updateSkin(*subject.mSkin, static_cast<int>(observer.getClientSubId()));
                if (c.undoMirror.target<MirrorRestore>() != saved || !current.matches(currentOwner(c, local())))
                    throw std::runtime_error("Observer changed during skin update");
                observer.mFirstPersonAnimationComponent.reset();
            }
            break;
        case ObserverHudStep::Offhand:
            syncOffhand(observer, subject, *hud);
            break;
        case ObserverHudStep::Air:
            if (auto slots = HudAirSlots::find(observer)) {
                if (auto source = HudAirSlots::find(subject)) {
                    if (!saved->savedAir) {
                        bool const breathing = observer.getStatusFlag(ActorFlags::Breathing);
                        saved->savedAir = HudAir{slots->air, slots->maxAir, breathing};
                    }
                    slots->apply(observer, {source->air, source->maxAir, subject.getStatusFlag(ActorFlags::Breathing)});
                } else if (saved->savedAir) {
                    slots->apply(observer, *saved->savedAir);
                    saved->savedAir.reset();
                }
            }
            break;
        case ObserverHudStep::HotbarAndSelection: {
            int const  remoteSlot = !saved->recorder && !state.recordedHotbarSlot ? subject.getSelectedItemSlot() : -1;
            auto const plan = core::replay::evaluateReplayHotbar(saved->recorder, state.recordedHotbarSlot, remoteSlot);
            // Recorder inventory packets target the observer. The hand pass borrows the held item separately.
            if (plan.selectionOnly) {
                if (!saved->syncRecorderSelection(observer, state.recordedHotbarSlot, false)) return false;
            } else {
                // Retain slots observed while following, even if the native remote inventory drops them.
                if (plan.cacheHeld) {
                    auto& bar = hotbars.cache.getOrCreate(subject.getRuntimeID().rawID);
                    bar.items[plan.selected] = subject.getCarriedItem();
                }
                syncHotbar(observer, subject, hotbars, *hud, plan.selected);
            }
            break;
        }
        case ObserverHudStep::Armor:
            syncArmor(observer, subject, *hud);
            break;
        case ObserverHudStep::Attributes:
            for (auto* attr : hudAttributes())
                if (auto value = readHudAttribute(subject, *attr))
                    writeHudAttribute(observer, *value, ObserverHudAttributeWriteMode::LiveMirror);
            break;
        }
    }
    if (hud) hud->state.forceWrite = false;
    return true;
}

core::replay::EnvironmentPresentationInput environmentInput(EnvironmentState const& env) {
    auto const rgb = env.solidSkyColor.value_or(Vec3{});
    return {
        .timeOfDay           = env.timeOfDay,
        .rainLevel           = env.rainLevel,
        .lightningLevel      = env.lightningLevel,
        .partialTickOverride = env.partialTickOverride,
        .hasSolidSky         = env.solidSkyColor.has_value(),
        .skyR                = rgb.x,
        .skyG                = rgb.y,
        .skyB                = rgb.z,
        // Windows also needs the weather hooks to suppress fog for a solid sky.
        .disableFog          = env.disableFog || env.solidSkyColor.has_value(),
        .stopDaylightCycle   = env.stopDaylightCycle,
        .lockWeather         = env.lockWeather,
        .weatherMode         = env.weatherMode,
    };
}

void restoreOverrides(
    Context& c, LocalPlayer& p, core::replay::EnvironmentPresentationInput const& next, bool overrideFog
) {
    // A native mirror restore can re-enter the client before we get to the world overrides.
    if (local() != &p || !ownsBaseline(c, currentOwner(c, &p))) return;
    auto const old = c.presentation.load();
    if (!old) return;
    auto const& base  = *c.baseline;
    auto const  owned = core::replay::computeEnvironmentFieldOwnership(next, environmentInput(old->environment));
    auto&       d     = p.getDimension();
    if (owned.time && !next.timeOfDay) p.getLevel().setTime(base.time);
    // Daylight is driven by the visual clock on Windows, independently of Level::setTime.
    if (owned.daylightCycle && !next.stopDaylightCycle) visuals::setReplayWorldTimeState(base.time, true, 0.0f);
    if (d.mHasWeather && d.mWeather) {
        if (owned.rain && !next.rainLevel) d.mWeather->mRainLevel = base.weather[0];
        if (owned.lightning && !next.lightningLevel) d.mWeather->mLightningLevel = base.weather[1];
        if ((owned.fog || owned.weatherOverride) && !overrideFog) d.mWeather->mFogLevel = base.weather[2];
    }
}
void restoreWorld(Context& c) {
    auto* player = local();
    // The HUD mode is global, so clear a stale subject even for a departed owner.
    if (!player || !ownsBaseline(c, currentOwner(c, player))) {
        resetHudGameType(player);
        return;
    }
    if (c.undoMirror) std::exchange(c.undoMirror, {})(*player);
    else resetHudGameType(player);
    restoreOverrides(c, *player, {}, false);
}
void restorePresentationImpl(Context& c, bool cancelObserverServer) {
    if (cancelObserverServer) cancelServerObserver(c);
    if (!c.baseline) {
        resetHudGameType(local());
        return;
    }
    using Step = core::replay::ObserverPresentationRestoreStep;
    for (auto step : core::replay::kObserverPresentationRestoreOrder) {
        switch (step) {
        case Step::Preview:
            (void)visuals::setReplayContainerKeepOpen(false);
            break;
        case Step::Camera:
            if (ownsBaseline(c, currentOwner(c, local()))) c.undoCamera();
            break;
        case Step::World:
            restoreWorld(c);
            break;
        case Step::Undo:
            c.undoMirror = {};
            c.undoCamera = {};
            break;
        case Step::Perspective:
            if (auto ci = clientInstance()) ci->getOptions().setPlayerViewPerspective(c.baseline->perspective);
            break;
        case Step::Hud:
            visuals::setHudHiddenForExport(c.baseline->hud);
            break;
        case Step::Subject:
            visuals::setReplaySubject({});
            visuals::setReplaySubjectRecorder(false);
            visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Follow, false);
            visuals::setReplaySubjectThirdPerson(false);
            break;
        case Step::Visibility:
            visuals::clearEntityVisibility();
            break;
        case Step::Environment:
            visuals::setReplayWorldTimeOverride({});
            visuals::setReplayWeatherOverride(visuals::ReplayWeatherMode::Recorded);
            visuals::setReplaySolidSky(false, 0);
            visuals::setReplayWorldEnvActive(false);
            break;
        case Step::Presentation:
            c.presentation.store({});
            break;
        case Step::Baseline:
            c.baseline.reset();
            break;
        }
    }
}
std::mutex& hotbarRegistryMutex() {
    static auto* mutex = new std::mutex();
    return *mutex;
}
std::unordered_map<Context const*, ReplayHotbarStore*>& hotbarRegistry() {
    static auto* registry = new std::unordered_map<Context const*, ReplayHotbarStore*>();
    return *registry;
}
void registerHotbarStore(Context const& c, ReplayHotbarStore& store) {
    std::lock_guard lock(hotbarRegistryMutex());
    hotbarRegistry()[&c] = &store;
}
void unregisterHotbarStore(Context const& c, ReplayHotbarStore& store) noexcept {
    std::lock_guard lock(hotbarRegistryMutex());
    auto&           registry = hotbarRegistry();
    if (auto it = registry.find(&c); it != registry.end() && it->second == &store) registry.erase(it);
}
} // namespace
void clearFollowedHotbars(Context& c) noexcept {
    std::lock_guard lock(hotbarRegistryMutex());
    auto&           registry = hotbarRegistry();
    if (auto it = registry.find(&c); it != registry.end() && it->second) it->second->reset();
}
std::shared_ptr<FollowedHudMirror> activeNonRecorderHudMirror(Context& c) noexcept {
    if (!c.onOwner()) return {};
    auto* player = local();
    if (!player || !ownsBaseline(c, currentOwner(c, player))) return {};
    auto* saved = c.undoMirror.target<MirrorRestore>();
    if (!saved || saved->recorder || !saved->hud || !saved->hud->state.active) return {};
    return saved->hud;
}
void restorePresentation(Context& c) {
    restorePresentationImpl(c, true);
}
bool ownsPointer(Context& c, uint32_t id, float x, float y, bool down, bool released) {
    std::lock_guard l(c.mutex);
    if (!c.input.focused) return false;
    if (auto it = c.ownedPointers.find(id); it != c.ownedPointers.end()) {
        bool const owned = it->second;
        if (released) c.ownedPointers.erase(it);
        return owned;
    }
    auto hit = [&](ScreenRect const& r) { return x >= r.x && y >= r.y && x < r.x + r.width && y < r.y + r.height; };
    bool const owned = core::ui::overlayOwnsPointerDown(
        c.input.consumeAllInput,
        std::ranges::any_of(c.input.uiHitRects, hit),
        std::ranges::any_of(c.input.passthroughExclusions, hit)
    );
    if (down && !released) c.ownedPointers.try_emplace(id, owned);
    return owned;
}
} // namespace native
namespace view {
namespace {
using namespace native;

class WindowsViewDriver final : public game::ICameraPresentationCap {
    game::Context&                                           mContext;
    ReplayHotbarStore                                        mHotbars;
    std::weak_ptr<core::replay::EntityRenderPoseStore const> mHotbarPoseStore;
    uint64_t                                                 mHotbarPoseStoreToken{};
    void   syncHotbarEpoch(WorldGuard);
    Status applyPresentation(WorldGuard, Presentation const&, bool replayingPrevious);

public:
    explicit WindowsViewDriver(game::Context& context) : mContext(context) {
        registerHotbarStore(mContext, mHotbars);
    }
    ~WindowsViewDriver() override { unregisterHotbarStore(mContext, mHotbars); }
    Status applyPresentation(WorldGuard, Presentation const&) override;
    Result<PlayerPose> readPlayerPose(WorldGuard) override;
    Result<RenderedCamera> readRenderedCamera(WorldGuard) override;
    Result<float> readRenderedFov(WorldGuard, uint64_t) override;
    Status setObserverFeet(WorldGuard, Vec3, float, float) override;
    Result<Ticket> setServerObserverFeet(WorldGuard, Vec3, float, float, std::function<void(Status)>) override;
    Status resetMovementCorrection(WorldGuard) override;
    Status setInputAuthority(InputAuthorityState const&) override;
    Status clearParticles(WorldGuard) override;
};

Status WindowsViewDriver::applyPresentation(WorldGuard g, Presentation const& s) {
    return applyPresentation(g, s, false);
}
Status WindowsViewDriver::applyPresentation(WorldGuard g, Presentation const& s, bool replayingPrevious) {
    auto& c = mContext;
    if (auto e = check(c, g, __func__); e.code != ErrorCode::None) return e;
    auto        cam     = s.camera;
    auto const& v       = s.visibility;
    auto const& o       = s.observer;
    auto const  env     = environmentInput(s.environment);
    auto const  envPlan = core::replay::evaluateEnvironmentPresentation(env);
    auto const  bits    = client::capabilityBits(c);
    auto        sorted  = [](auto& a) { return std::ranges::is_sorted(a) && std::ranges::adjacent_find(a) == a.end(); };
    if (cam.mode > CameraMode::ExportDriven || cam.clearMode > ClearCameraMode::RestoreAndCancel
        || (cam.pose && !validateAndClampCameraPose(*cam.pose))
        || ((cam.mode == CameraMode::Override || cam.mode == CameraMode::ExportDriven) && !cam.pose)
        || !sorted(v.hiddenRuntimeIds) || !sorted(v.scene.hiddenEntities)
        || (!v.hiddenRuntimeIds.empty() && !v.hiddenRuntimeIds.front()) || !envPlan.validUnitRanges)
        return invalid(__func__);
    if ((env.hasSolidSky && !bits.has(CapBit::SolidSky)) || (v.scene.hideParticles && !bits.has(CapBit::HideParticles))
        || (v.pauseParticleAging && !bits.has(CapBit::ParticleAging))
        || (v.screenPreview && !bits.has(CapBit::ScreenPreview))
        || (!v.firstPersonHandsVisible && !bits.has(CapBit::FirstPersonHands))
        || (cam.pose && cam.pose->roll && !bits.has(CapBit::CameraRoll)))
        return unavailable(__func__);
    auto*      p           = local();
    auto const current     = currentOwner(c, p);
    bool const sameOwner   = ownsBaseline(c, current);
    bool const emptyTarget = core::replay::isPresentationEmptyTarget({
        .nativeFree              = cam.mode == CameraMode::NativeFree,
        .hasCameraPose           = cam.pose.has_value(),
        .thirdPerson             = cam.thirdPerson,
        .hasObserverTarget       = o.subjectActorId || o.followedRuntimeId || o.followActive || o.followingRecorder,
        .mirrorSkin              = o.mirrorSkin,
        .mirrorHud               = o.mirrorHud,
        .hasSceneFilter          = !v.scene.isDefault(),
        .hasHiddenRuntimeIds     = !v.hiddenRuntimeIds.empty(),
        .hideSubject             = v.hideSubject,
        .hideHud                 = v.hideHud,
        .firstPersonHandsVisible = v.firstPersonHandsVisible,
        .pauseParticleAging      = v.pauseParticleAging,
        .screenPreview           = v.screenPreview,
        .hasHandPass             = core::replay::subjectHandPass(s, g).has_value(),
        .needsEnvBaseline        = envPlan.needsBaseline,
        .hasSolidSky             = env.hasSolidSky,
        .disableFog              = env.disableFog,
        .hasPartialTickOverride  = env.partialTickOverride.has_value(),
    });
    auto const previous = sameOwner ? c.presentation.load() : nullptr;
    auto const plan     = core::replay::evaluatePresentationTransition({
        .emptyTarget       = emptyTarget,
        .restoreAndCancel  = cam.clearMode == ClearCameraMode::RestoreAndCancel,
        .nativeFreeMode    = cam.mode == CameraMode::NativeFree,
        .hasActiveBaseline = sameOwner,
        .hasPreviousMirror = bool(previous),
    });
    if (emptyTarget) {
        if (plan.clearCameraUndoBeforeRestore && sameOwner) c.undoCamera.target<CameraRestore>()->undo.clear();
        restorePresentationImpl(c, plan.cancelServerObserverBeforeApply);
        return okStatus();
    }
    if (!current.valid()) return stale(__func__);
    auto& l       = p->getLevel();
    auto& dim     = p->getDimension();
    auto& options = clientInstance()->getOptions();
    auto* subject = o.subjectActorId ? l.fetchEntity(ActorUniqueID{*o.subjectActorId}, false) : nullptr;
    if (o.followedRuntimeId) {
        auto* target = l.getRuntimeEntity(ActorRuntimeID{o.followedRuntimeId}, false);
        if (!target || (o.subjectActorId && subject != target)) return stale(__func__);
        subject = target;
    }
    if ((o.followActive || v.hideSubject || o.subjectActorId) && !subject) return stale(__func__);
    if (subject && subject->getDimensionId() != p->getDimensionId()) return stale(__func__);
    if ((o.mirrorSkin || o.mirrorHud) && (!subject || !subject->isPlayer())) return invalid(__func__);
    if (o.mirrorSkin
        && (!p->mSkin || !p->mSkin->mSkinImpl || !static_cast<Player*>(subject)->mSkin
            || !static_cast<Player*>(subject)->mSkin->mSkinImpl))
        return unavailable(__func__);
    if ((envPlan.owned.rain || envPlan.owned.lightning || envPlan.overrideFog)
        && (!dim.mHasWeather || !dim.mWeather))
        return unavailable(__func__);
    auto resolve = [&](std::string_view key) -> std::optional<int64_t> {
        std::optional<int64_t> recorderId;
        if (key.empty() && o.followingRecorder && subject) recorderId = subject->getOrCreateUniqueID().rawID;
        if (auto id = core::replay::resolveCameraSubjectKey(key, recorderId)) return id;
        if (key.starts_with(core::replay::EntityChoicePrefix))
            key.remove_prefix(core::replay::EntityChoicePrefix.size());
        for (auto* a : l.getRuntimeActorList())
            if (a && a->isPlayer() && static_cast<Player*>(a)->getUuid().asString() == key)
                return a->getOrCreateUniqueID().rawID;
        return {};
    };
    core::replay::EntityVisibilityDiff diff;
    auto                               visible = diff.computeUpdate(v.scene, g.sessionId, resolve);
    if (!visible) return invalid(__func__);
    for (auto id : v.hiddenRuntimeIds) {
        auto* a = l.getRuntimeEntity(ActorRuntimeID{id}, false);
        if (!a || a->getDimensionId() != p->getDimensionId()) return stale(__func__);
        visible->hiddenUniqueIds.insert(a->getOrCreateUniqueID().rawID);
    }
    auto next                    = std::make_shared<Presentation>(s);
    next->camera                 = cam;
    next->environment.disableFog = env.disableFog;
    if (c.baseline && !sameOwner) restorePresentationImpl(c, false);
    if (!c.baseline) {
        Context::Baseline base{
            g,
            options.getPlayerViewPerspective(),
            visuals::isWholeHudHiddenNow(),
            static_cast<int>(l.getTime()),
            {}
        };
        if (dim.mHasWeather && dim.mWeather)
            base.weather = {dim.mWeather->mRainLevel, dim.mWeather->mLightningLevel, dim.mWeather->mFogLevel};
        c.undoCamera = CameraRestore{c, current, {}};
        c.baseline   = base;
    }
    auto rollback = [&] {
        c.presentation.store(next);
        restorePresentationImpl(c, false);
        // Preserve the pending observer even when replaying an earlier NativeFree presentation.
        bool const ownerMatches = previous && current.matches(currentOwner(c, local()));
        if (core::replay::shouldReplayObserverRollback(plan, bool(previous), ownerMatches, replayingPrevious))
            (void)applyPresentation(g, *previous, true);
    };
    try {
        auto const* saved = plan.restoreBeforeApply ? c.undoMirror.target<MirrorRestore>() : nullptr;
        auto const  reuse = core::replay::evaluateObserverMirrorReuse({
            .ownerMatches    = saved && saved->owner.matches(current),
            .subjectMatches  = saved && subject && saved->subjectId == subject->getOrCreateUniqueID().rawID,
            .recorderMatches = saved && saved->recorder == o.followingRecorder,
            .skinFlagMatches = saved && bool(saved->skin) == o.mirrorSkin,
            .hudFlagMatches  = saved && bool(saved->hud) == o.mirrorHud,
        });
        switch (core::replay::evaluateObserverPreApply(plan.restoreBeforeApply, reuse)) {
        case core::replay::ObserverPreApplyAction::ResetHudMode:
            resetHudGameType(p);
            break;
        case core::replay::ObserverPreApplyAction::RestoreOverrides:
            restoreOverrides(c, *p, env, envPlan.overrideFog);
            break;
        case core::replay::ObserverPreApplyAction::RestoreWorld:
            restoreWorld(c);
            break;
        }
        if (!visuals::setReplayContainerKeepOpen(v.containerKeepOpen))
            throw std::runtime_error("Container hook unavailable");
        if (cam.mode == CameraMode::NativeFree) {
            if (!ownsBaseline(c, currentOwner(c, local()))) throw std::runtime_error("Camera owner changed");
            if (cam.clearMode == ClearCameraMode::RestoreAndCancel) c.undoCamera();
            else c.undoCamera.target<CameraRestore>()->undo.clear();
        } else if (cam.pose && !cameraWrite(c, *cam.pose)) throw std::runtime_error("Camera unavailable");
        if (o.mirrorHud || o.mirrorSkin) {
            syncHotbarEpoch(g);
            if (!mirror(c, mHotbars, *p, *static_cast<Player*>(subject), o)) {
                rollback();
                return error(ErrorCode::Unavailable, "observerSkinHud", "Recorder hotbar selection failed");
            }
        }
        bool const allowFreeCamThirdPerson = c.editorContext && c.editorContext->allowFreeCamThirdPerson();
        int const  currentPerspective      = options.getPlayerViewPerspective();
        int const  desiredPerspective      = core::replay::resolveEffectiveViewPerspective(
            cam.mode != CameraMode::NativeFree,
            o.followActive,
            cam.thirdPerson,
            allowFreeCamThirdPerson,
            currentPerspective,
            c.baseline->perspective
        );
        if (currentPerspective != desiredPerspective) options.setPlayerViewPerspective(desiredPerspective);
        std::optional<visuals::EntityRenderKey> key;
        if (subject) {
            auto strict = l.fetchStrictEntity(subject->getOrCreateUniqueID(), false);
            auto entity = *strict.mEntity;
            if (!entity.isNull()) key = visuals::EntityRenderKey{strict.mRegistryId, entity.mRawId};
        }
        bool const player = key && subject->isPlayer();
        if (key) visuals::setReplaySubjectEntity(player, player ? 0.0f : entityEyeHeight(*subject));
        visuals::setReplaySubject(key);
        visuals::setReplaySubjectRecorder(o.followingRecorder);
        visuals::setReplaySubjectThirdPerson(cam.thirdPerson);
        auto const visualPlan = core::replay::evaluateObserverVisuals(
            v.hideSubject,
            cam.thirdPerson,
            v.hideHud,
            c.baseline->hud,
            o.followActive && player,
            visuals::isWholeHudHiddenNow()
        );
        visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Follow, visualPlan.hideSubject);
        visuals::setHudHiddenForExport(visualPlan.hideHud);
        visuals::setEntityVisibility(std::move(*visible));
        visuals::setReplayWorldEnvActive(envPlan.envActive);
        auto const clock = core::replay::evaluateObserverWorldClock(
            envPlan.envActive, env.timeOfDay, c.baseline->time, env.stopDaylightCycle, env.partialTickOverride
        );
        if (clock.publish) visuals::setReplayWorldTimeState(clock.time, clock.running, clock.partial);
        visuals::setReplayWorldTimeOverride(env.timeOfDay);
        visuals::setReplayWeatherOverride(envPlan.effectiveWeather);
        visuals::setReplaySolidSky(env.hasSolidSky, core::replay::packSolidSkyRgb(env.skyR, env.skyG, env.skyB));
        if (env.timeOfDay) l.setTime(*env.timeOfDay);
        if (dim.mHasWeather && dim.mWeather) {
            auto& w = *dim.mWeather.get();
            if (env.rainLevel) w.mRainLevel = *env.rainLevel;
            if (env.lightningLevel) w.mLightningLevel = *env.lightningLevel;
            if (envPlan.overrideFog)
                w.mFogLevel = env.disableFog ? 0.0f : visuals::targetFogLevelForMode(envPlan.effectiveWeather);
        }
        c.presentation.store(std::move(next));
        if (core::replay::shouldCommitObserverCancel(plan, replayingPrevious)) cancelServerObserver(c);
        return okStatus();
    } catch (...) {
        rollback();
        return failed(__func__);
    }
}
Result<PlayerPose> WindowsViewDriver::readPlayerPose(WorldGuard g) {
    auto& c = mContext;
    if (auto e = check(c, g, __func__); e.code != ErrorCode::None) return e;
    auto* p   = local();
    auto  pos = p->getPosition();
    auto  r   = p->getRotation();
    auto  fov = c.renderedFov;
    auto const pitch = core::camera::validateCameraPitch(r.x);
    if (!pitch) return failed(__func__);
    return PlayerPose{
        pos.x,
        pos.y,
        pos.z,
        r.y,
        *pitch,
        core::replay::resolveReplayCameraFov(fov, core::camera::kDefaultCameraFov),
        true,
        true,
        true,
        fov.has_value(),
        true,
        p->isOnGround()
    };
}
Result<RenderedCamera> WindowsViewDriver::readRenderedCamera(WorldGuard g) {
    auto& c = mContext;
    if (auto e = check(c, g, __func__); e.code != ErrorCode::None) return e;
    using core::replay::ReplayCameraReadSource;
    auto const renderer = editor::graphics::currentRendererCameraState();
    auto const client   = renderer ? std::nullopt : visuals::captureClientCamera();
    auto const source   = core::replay::resolveReplayCameraReadSource(renderer.has_value(), client.has_value());
    if (source == ReplayCameraReadSource::Unavailable) return busy(__func__);
    auto const&    pose = source == ReplayCameraReadSource::Renderer ? *renderer : *client;
    float const    fov  = core::replay::resolveReplayCameraFov(c.renderedFov, pose.fov);
    auto*          a    = clientInstance()->getCameraActor();
    RenderedCamera result{
        {{pose.x, pose.y, pose.z}, pose.yaw, pose.pitch, pose.roll, fov, true},
        {},
        a && a != local(),
        c.frameIndex
    };
    if (!validateAndClampCameraPose(result.pose)) return failed(__func__);
    if (core::replay::shouldCaptureReplaySleepingView(local()->isSleeping(), result.foreignCamera))
        result.sleepingView = result.pose;
    return result;
}
Result<float> WindowsViewDriver::readRenderedFov(WorldGuard g, uint64_t index) {
    auto& c = mContext;
    if (auto e = check(c, g, __func__); e.code != ErrorCode::None) return e;
    if (index != c.frameIndex) return busy(__func__);
    if (c.renderedFov) return *c.renderedFov;
    auto r = readRenderedCamera(g);
    if (auto* e = errorOf(r)) return *e;
    return std::get<RenderedCamera>(r).pose.fov;
}
Status WindowsViewDriver::setObserverFeet(WorldGuard g, Vec3 feet, float yaw, float pitch) {
    auto& c = mContext;
    if (auto e = check(c, g, __func__); e.code != ErrorCode::None) return e;
    auto const validPitch = core::camera::validateCameraPitch(pitch);
    if (!finite(feet) || !std::isfinite(yaw) || !validPitch) return invalid(__func__);
    auto* p = local();
    p->teleport(::Vec3{feet.x, feet.y, feet.z}, p->getDimensionId(), ::Vec2{*validPitch, yaw});
    auto& state     = *p->mBuiltInComponents->mStateVectorComponent;
    state.mPosDelta = ::Vec3{};
    state.mPosPrev  = p->getPosition();
    p->mBuiltInComponents->mActorRotationComponent->mRotPrev = p->getRotation();
    auto& context = p->getEntityContext();
    if (auto interp = context.tryGetComponent<MovementInterpolatorComponent>()) {
        *interp->mPos          = p->getPosition();
        *interp->mRot          = p->getRotation();
        interp->mHeadYaw       = yaw;
        interp->mPositionSteps = 0;
        interp->mRotationSteps = 0;
        interp->mHeadYawSteps  = 0;
    }
    context.removeComponent<MovementWasCorrectedComponent>();
    return okStatus();
}
Result<Ticket> WindowsViewDriver::setServerObserverFeet(
    WorldGuard g, Vec3 feet, float yaw, float pitch, std::function<void(Status)> done
) {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    auto const validPitch = core::camera::validateCameraPitch(pitch);
    if (!validPitch) return invalid(__func__);
    auto const expectedGen = cancelServerObserver(c);
    return teleportServer(c, g, g.dimensionId, feet, yaw, *validPitch, std::move(done), expectedGen);
}
Status WindowsViewDriver::resetMovementCorrection(WorldGuard g) {
    auto& c = mContext;
    if (auto e = check(c, g, __func__); e.code != ErrorCode::None) return e;
    local()->getEntityContext().removeComponent<MovementWasCorrectedComponent>();
    return okStatus();
}
Status WindowsViewDriver::setInputAuthority(InputAuthorityState const& s) {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    auto valid = [](ScreenRect const& r) {
        return std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.width) && std::isfinite(r.height)
            && r.width >= 0 && r.height >= 0;
    };
    if (s.cameraMode > CameraMode::ExportDriven || !std::ranges::all_of(s.uiHitRects, valid)
        || !std::ranges::all_of(s.passthroughExclusions, valid))
        return invalid(__func__);
    std::lock_guard l(c.mutex);
    c.input = s;
    if (!s.focused) c.ownedPointers.clear();
    return okStatus();
}
void WindowsViewDriver::syncHotbarEpoch(WorldGuard g) {
    std::shared_ptr<core::replay::EntityRenderPoseStore const> store;
    {
        std::lock_guard lock(mContext.mutex);
        store = mContext.entityPoseSampler.store;
    }
    if (mHotbarPoseStore.lock() != store) {
        ++mHotbarPoseStoreToken;
        mHotbarPoseStore = store;
    }
    core::replay::ReplayHotbarCacheEpoch const epoch{
        .worldSessionId    = g.sessionId,
        .seekGeneration    = core::replay::ReplayCameraController::previewSeekFinishCount(),
        .poseStoreToken    = mHotbarPoseStoreToken,
        .lastCommittedTick = store ? store->lastCommittedTick() : -1,
    };
    (void)mHotbars.cache.syncEpoch(epoch);
}
Status WindowsViewDriver::clearParticles(WorldGuard g) {
    auto& c = mContext;
    if (auto e = check(c, g, __func__); e.code != ErrorCode::None) return e;
    // WorldDriver invokes clearParticles on snapshots, stale seeks, and dimension transitions.
    clearFollowedHotbars(c);
    auto* renderer = clientInstance()->getLevelRenderer();
    if (!renderer) return unavailable(__func__);
    auto particles = renderer->mParticleEngine.get();
    if (particles) particles->clear();
    if (auto systems = renderer->mParticleSystemEngine.get()) systems->clear();
    if (particles)
        [](auto& engine) {
            if constexpr (requires { engine.onDimensionChanged(); }) engine.onDimensionChanged();
        }(*particles);
    return okStatus();
}
} // namespace
} // namespace view
} // namespace playback::game

namespace playback::platform::windows::drivers {
std::unique_ptr<game::ICameraPresentationCap> makeViewDriver(game::Context& c) {
    return std::make_unique<game::view::WindowsViewDriver>(c);
}
} // namespace playback::platform::windows::drivers
