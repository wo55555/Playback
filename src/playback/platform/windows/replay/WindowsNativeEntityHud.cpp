#include "playback/platform/windows/replay/WindowsNativeEntityView.h"

#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/visuals/ReplayHudHooks.h"

#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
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
#include "mc/world/level/GameType.h"
#include "mc/world/level/Level.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace playback::platform::windows::replay {
namespace {

using ArmorSlot = SharedTypes::Legacy::ArmorSlot;
constexpr std::array HudArmorSlots{ArmorSlot::Head, ArmorSlot::Torso, ArmorSlot::Legs, ArmorSlot::Feet};

Player* observerOf(WindowsReplayContext& context) {
    std::lock_guard lock(context.stateMutex);
    return context.replayPlayer;
}

Player* subjectOf(Player* observer, int64_t id) {
    if (!observer) return nullptr;
    auto* actor = observer->getLevel().fetchEntity(ActorUniqueID{id}, false);
    return actor && actor != observer && actor->isPlayer() ? static_cast<Player*>(actor) : nullptr;
}

bool sameHudStack(ItemStack const& left, ItemStack const& right) {
    if (left.isNull() || right.isNull()) return left.isNull() && right.isNull();
    return left.getId() == right.getId() && left.hasSameAuxValue(right) && left.mCount == right.mCount
        && left.hasSameUserData(right);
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

void writeHudAttribute(Player& observer, FollowedHudMirror::SavedAttribute const& value) {
    auto const& attribute = Attribute::getByName(value.name);
    if (*attribute.mName != value.name) return;
    auto* attributes = mutableAttributesOf(observer);
    if (!attributes) return;
    auto instance = mutableAttributeInstance(*attributes, attribute);
    if (!game::compat::isValidAttributeInstance(instance.mPtr)) return;

    // Keep the observer's modifiers while replacing the subject's HUD values.
    AttributeData data{*instance.mPtr};
    data.mCurrentValue    = value.current;
    data.mMinValue        = value.min;
    data.mMaxValue        = value.max;
    data.mDefaultValue    = value.defaultValue;
    data.mDefaultMinValue = value.defaultMin;
    data.mDefaultMaxValue = value.defaultMax;
    if (value.name == *SharedAttributes::HEALTH().mName && data.mCurrentValue < 1.0f) data.mCurrentValue = 1.0f;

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

void syncHotbar(Player& observer, Player& subject, FollowedHudMirror& mirror, ReplayHotbarStore const* store) {
    ReplayHotbar const* hotbar = nullptr;
    if (store) {
        auto const tracked = store->entries.find(subject.getRuntimeID().rawID);
        if (tracked != store->entries.end()) hotbar = &tracked->second;
    }
    int const selected =
        std::clamp(hotbar && hotbar->selected >= 0 ? hotbar->selected : subject.getSelectedItemSlot(), 0, 8);
    auto&     inventory        = observer.getInventory();
    auto&     subjectInventory = subject.getInventory();
    int const liveSelected     = observer.getSelectedItemSlot();
    if (liveSelected != mirror.writtenSelected) mirror.savedSelected = liveSelected;
    for (int slot = 0; slot < 9; ++slot) {
        auto const  index = static_cast<size_t>(slot);
        auto const& live  = inventory.getItem(slot);
        if (mirror.writtenSelected < 0 || !sameHudStack(live, mirror.writtenHotbar[index])) {
            mirror.savedHotbar[index] = live;
        }
        // Remote inventories may be incomplete. Equipment packets fill gaps; the held item wins.
        ItemStack item = subjectInventory.getItem(slot);
        if (item.isNull() && hotbar) item = hotbar->items[index];
        if (slot == selected) item = subject.getCarriedItem();
        if (mirror.forceWrite || !sameHudStack(item, live)) inventory.setItem(slot, item);
        mirror.writtenHotbar[index] = item;
    }
    if ((mirror.forceWrite || liveSelected != selected) && observer.mInventory) {
        (void)observer.mInventory->selectSlot(selected, ContainerID::Inventory);
    }
    mirror.writtenSelected = selected;
}

} // namespace

void WindowsNativeEntityView::applyObserverSkin(int64_t playerId) {
    if (auto* subject = subjectOf(observerOf(mContext), playerId)) {
        // Persona renderers use the actor's rebuilt session-local skin when available.
        if (auto const& skin = subject->mSkin; skin && skin->mSkinImpl) return applyObserverSkin(*skin);
        auto const& entries = subject->getLevel().getPlayerList();
        auto const  entry   = entries.find(subject->getUuid());
        if (entry != entries.end() && entry->second.mSkin->mSkinImpl) return applyObserverSkin(*entry->second.mSkin);
    }
    restoreObserverSkin();
}

void WindowsNativeEntityView::applyObserverSkin(::SerializedSkinRef const& skin) {
    auto* observer = observerOf(mContext);
    if (!observer || !skin.mSkinImpl) return;
    if (!mObserverOriginalSkin) {
        auto const& current = observer->mSkin;
        if (current && current->mSkinImpl) {
            mObserverOriginalSkin  = std::make_unique<SerializedSkinRef>();
            *mObserverOriginalSkin = *current;
        }
    }
    observer->updateSkin(skin, static_cast<int>(observer->getClientSubId()));
    observer->mFirstPersonAnimationComponent.reset();
    mObserverSkinApplied = true;
}

void WindowsNativeEntityView::restoreObserverSkin() {
    if (!std::exchange(mObserverSkinApplied, false)) return;
    auto* observer = observerOf(mContext);
    if (!observer || !mObserverOriginalSkin || !mObserverOriginalSkin->mSkinImpl) return;
    observer->updateSkin(*mObserverOriginalSkin, static_cast<int>(observer->getClientSubId()));
    observer->mFirstPersonAnimationComponent.reset();
}

void WindowsNativeEntityView::syncFollowedPlayerHud(int64_t playerId) {
    Player* observer;
    bool    recorder;
    {
        std::lock_guard lock(mContext.stateMutex);
        observer = mContext.replayPlayer;
        recorder = mContext.recordedLocalPlayerId == ActorUniqueID{playerId}
                || (mContext.observerRenderState.followingRecorder
                    && mContext.observerRenderState.effectiveSubjectId == playerId);
    }
    auto* subject = subjectOf(observer, playerId);
    if (!subject || recorder) {
        restoreFollowedPlayerHud();
        if (subject) visuals::setReplayHudGameType(static_cast<int>(subject->getPlayerGameType()));
        return;
    }

    auto mode = subject->getPlayerGameType();
    if (mode == GameType::Spectator || mode == GameType::Default || mode == GameType::Undefined) {
        mode = GameType::Survival;
    }
    visuals::setReplayHudGameType(static_cast<int>(mode));

    if (!mFollowedHudMirror) mFollowedHudMirror = std::make_unique<FollowedHudMirror>();
    auto& mirror = *mFollowedHudMirror;
    if (!mirror.active) {
        for (auto const* attribute : hudAttributes()) {
            if (auto value = readHudAttribute(*observer, *attribute)) {
                mirror.savedAttributes.push_back(std::move(*value));
            }
        }
    }
    // Preserve recorder updates that arrived outside the diversion callback, even on a subject switch.
    for (size_t index = 0; index < HudArmorSlots.size(); ++index) {
        auto const& live = observer->getArmor(HudArmorSlots[index]);
        if (!mirror.active || !sameHudStack(live, mirror.writtenArmor[index])) mirror.savedArmor[index] = live;
    }
    auto const& liveOffhand = observer->getOffhandSlot();
    if (!mirror.active || !sameHudStack(liveOffhand, mirror.writtenOffhand)) mirror.savedOffhand = liveOffhand;

    mirror.forceWrite = !mirror.active || mirror.subjectId != ActorUniqueID{playerId};
    mirror.subjectId  = ActorUniqueID{playerId};
    mirror.active     = true;
    mFollowedPlayerId = playerId;
    syncHotbar(*observer, *subject, mirror, mReplayHotbars.get());
    bool const force = std::exchange(mirror.forceWrite, false);
    for (size_t index = 0; index < HudArmorSlots.size(); ++index) {
        auto const slot = HudArmorSlots[index];
        ItemStack  item = subject->getArmor(slot);
        if (force || !sameHudStack(item, observer->getArmor(slot))) observer->setArmor(slot, item);
        mirror.writtenArmor[index] = item;
    }
    ItemStack offhand = subject->getOffhandSlot();
    if (force || !sameHudStack(offhand, observer->getOffhandSlot())) observer->setOffhandSlot(offhand);
    mirror.writtenOffhand = offhand;

    for (auto const* attribute : hudAttributes()) {
        auto const wanted = readHudAttribute(*subject, *attribute);
        if (!wanted) continue;
        auto const shown = readHudAttribute(*observer, *attribute);
        if (!force && shown && shown->current == wanted->current && shown->max == wanted->max) continue;
        writeHudAttribute(*observer, *wanted);
    }
}

void WindowsNativeEntityView::restoreFollowedPlayerHud() {
    mFollowedPlayerId.reset();
    auto mirror = std::move(mFollowedHudMirror);
    if (!mirror || !mirror->active) return;
    auto* observer = observerOf(mContext);
    if (!observer) return;
    auto& inventory = observer->getInventory();
    for (int slot = 0; slot < 9; ++slot) inventory.setItem(slot, mirror->savedHotbar[static_cast<size_t>(slot)]);
    for (size_t index = 0; index < HudArmorSlots.size(); ++index) {
        observer->setArmor(HudArmorSlots[index], mirror->savedArmor[index]);
    }
    observer->setOffhandSlot(mirror->savedOffhand);
    if (observer->mInventory) (void)observer->mInventory->selectSlot(mirror->savedSelected, ContainerID::Inventory);
    for (auto const& attribute : mirror->savedAttributes) writeHudAttribute(*observer, attribute);
}

void WindowsNativeEntityView::syncFollowedPlayerHotbar(int64_t playerId) {
    if (!mFollowedHudMirror || !mFollowedHudMirror->active || mFollowedPlayerId != playerId) {
        return syncFollowedPlayerHud(playerId);
    }
    auto* observer = observerOf(mContext);
    auto* subject  = subjectOf(observer, playerId);
    if (!subject) return restoreFollowedPlayerHud();
    syncHotbar(*observer, *subject, *mFollowedHudMirror, mReplayHotbars.get());
}

void WindowsNativeEntityView::syncFollowedPlayerHudFromContext() {
    auto const state = mContext.snapshotObserverRenderState();
    if (state.followViewActive && state.effectiveSubjectId.has_value()) {
        syncFollowedPlayerHud(*state.effectiveSubjectId);
    } else if (mFollowedHudMirror && mFollowedHudMirror->active) {
        restoreFollowedPlayerHud();
    }
}

void WindowsNativeEntityView::attachToContext() {
    std::lock_guard lock(mContext.stateMutex);
    mContext.divertFollowedHudItem = [this](ItemStack const& item, int armorSlot, bool offhand) {
        return divertFollowedHudItem(item, armorSlot, offhand);
    };
    mAttached = true;
}

void WindowsNativeEntityView::detachFromContext() {
    std::lock_guard lock(mContext.stateMutex);
    if (!mAttached) return;
    mContext.divertFollowedHudItem = nullptr;
    mAttached                      = false;
}

bool WindowsNativeEntityView::divertFollowedHudItem(ItemStack const& item, int armorSlot, bool offhand) {
    if (!mFollowedHudMirror || !mFollowedHudMirror->active) return false;
    auto& mirror = *mFollowedHudMirror;
    if (offhand) {
        mirror.savedOffhand = item;
    } else if (armorSlot >= 0 && static_cast<size_t>(armorSlot) < mirror.savedArmor.size()) {
        mirror.savedArmor[static_cast<size_t>(armorSlot)] = item;
    } else if (armorSlot < 0 && mirror.savedSelected >= 0
               && static_cast<size_t>(mirror.savedSelected) < mirror.savedHotbar.size()) {
        mirror.savedHotbar[static_cast<size_t>(mirror.savedSelected)] = item;
    }
    ++mirror.diverted;
    return true;
}

} // namespace playback::platform::windows::replay
