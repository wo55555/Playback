#include "playback/platform/windows/replay/WindowsNativeEntityView.h"

#include "playback/core/replay/ReplayTypes.h"
#include "playback/visuals/ReplayEntityVisibility.h"

#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/deps/ecs/strict/StrictEntityContext.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/platform/UUID.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorCategory.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/Level.h"
#include "mc/world/scores/Objective.h"
#include "mc/world/scores/Scoreboard.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace playback::platform::windows::replay {
namespace {

struct RosterContext {
    Player*                      observer;
    std::optional<ActorUniqueID> recorder;
};

RosterContext rosterContext(WindowsReplayContext const& context) {
    std::lock_guard lock(context.stateMutex);
    return {context.replayPlayer, context.recordedLocalPlayerId};
}

std::string firstNameLine(std::string name) {
    if (auto const cut = name.find_first_of("\r\n"); cut != std::string::npos) name.resize(cut);
    while (!name.empty() && name.back() == ' ') name.pop_back();
    return name;
}

std::string entityLabel(Actor const& actor) {
    auto const& tag = actor.getNameTag();
    std::string label;
    label.reserve(tag.size());
    for (size_t i = 0; i < tag.size(); ++i) {
        if (tag[i] == '\n' || tag[i] == '\r') break;
        // Skip the UTF-8 section sign and its formatting code.
        if (tag[i] == '\xC2' && i + 1 < tag.size() && tag[i + 1] == '\xA7') {
            i += 2;
            continue;
        }
        label.push_back(tag[i]);
    }
    auto const first = label.find_first_not_of(' ');
    if (first != std::string::npos) return label.substr(first, label.find_last_not_of(' ') - first + 1);
    std::string type = actor.getTypeName();
    if (type.starts_with("minecraft:")) type.erase(0, 10);
    return type;
}

template <class ActorT>
float eyeHeight(ActorT const& actor, bool mob) {
    auto const eyes = [&] {
        if constexpr (requires { actor.getEyePos(); }) return actor.getEyePos();
        else return actor.getAttachPos(SharedTypes::Legacy::ActorLocation::Eyes);
    }();
    float const eye = eyes.y - actor.getPosition().y;
    if (std::isfinite(eye) && eye > 0.05f && eye < 64.0f) return eye;
    auto const& box    = actor.getAABB();
    float const height = box.max.y - box.min.y;
    if (!std::isfinite(height) || height <= (mob ? 0.0f : 0.05f)) return 0.0f;
    return height * (mob ? 0.85f : 0.5f);
}

std::optional<visuals::EntityRenderKey> renderKeyFor(Level const& level, ActorUniqueID id) {
    auto const context = level.fetchStrictEntity(id, false);
    auto const entity  = *context.mEntity;
    if (entity.isNull()) return std::nullopt;
    return visuals::EntityRenderKey{context.mRegistryId, entity.mRawId};
}

visuals::EntityRenderPose actorPose(Actor const& actor) {
    auto const& context  = actor.getEntityContext();
    auto const& pos      = actor.getPosition();
    auto const  rotation = actor.getRotation();
    auto const  head     = context.tryGetComponent<ActorHeadRotationComponent>();
    auto const  body     = context.tryGetComponent<MobBodyRotationComponent>();
    return {
        {pos.x, pos.y, pos.z},
        rotation.x,
        rotation.y,
        head ? static_cast<float>(head->mYHeadRot) : rotation.y,
        body ? static_cast<float>(body->mYBodyRot) : rotation.y
    };
}

} // namespace

std::vector<ports::ReplayEntityInfo> WindowsNativeEntityView::nativeReplayEntities() const {
    std::lock_guard lock(mReplayEntitiesMutex);
    return mReplayEntities;
}

std::vector<ports::ReplayPlayerInfo> WindowsNativeEntityView::nativeReplayPlayers() const {
    std::vector<ports::ReplayPlayerInfo> players;
    {
        std::lock_guard lock(mReplayPlayersMutex);
        players.reserve(mReplayPlayers.size());
        for (auto const& [uuid, record] : mReplayPlayers) {
            players.push_back({uuid, record.name, record.recorder, record.present});
        }
    }
    std::sort(players.begin(), players.end(), [](auto const& a, auto const& b) {
        if (a.recorder != b.recorder) return a.recorder;
        return a.name < b.name;
    });
    return players;
}

void WindowsNativeEntityView::setEntityVisibility(core::replay::EntityVisibilityState const& state) {
    visuals::setEntityVisibility(state);
}

void WindowsNativeEntityView::clearEntityVisibility() { visuals::clearEntityVisibility(); }

void WindowsNativeEntityView::setSubjectHidden(int64_t actorId, bool hidden) {
    if (!hidden && mHiddenSubjectId && *mHiddenSubjectId != actorId) return;
    ActorUniqueID const id{actorId};
    auto*               level = mContext.replayLevel();
    auto*               actor = level ? level->fetchEntity(id, false) : nullptr;
    auto const          key   = actor && !actor->isLocalPlayer() ? renderKeyFor(*level, id) : std::nullopt;
    if (!key) {
        visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Follow, false);
        visuals::setReplaySubject(std::nullopt);
        mHiddenSubjectId.reset();
        return;
    }

    // A stationary subject may never have received a movement sample.
    auto const previous = mEntityRenderKeys.find(id);
    if (previous == mEntityRenderKeys.end() || previous->second != *key) {
        if (previous != mEntityRenderKeys.end()) visuals::removeReplayEntityPose(previous->second);
        auto const pose = actorPose(*actor);
        mEntityRenderKeys.insert_or_assign(id, *key);
        visuals::queueReplayEntityPose(*key, pose, pose);
    }
    bool const player = actor->isPlayer();
    visuals::setReplaySubjectRecorder(player && rosterContext(mContext).recorder == id);
    visuals::setReplaySubjectEntity(player, player ? 0.0f : eyeHeight(*actor, true));
    visuals::setReplaySubject(*key);
    visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Follow, hidden);
    if (hidden) mHiddenSubjectId = actorId;
    else mHiddenSubjectId.reset();
}

bool WindowsNativeEntityView::clearRecordedEntities(std::span<int64_t const> actorIds) {
    auto* level = mContext.replayLevel();
    if (!level) return false;
    for (auto const rawId : actorIds) {
        ActorUniqueID const id{rawId};
        auto*               actor = level->fetchEntity(id, false);
        if (actor && actor->isLocalPlayer()) continue;
        if (mFollowedPlayerId == rawId) {
            restoreObserverSkin();
            restoreFollowedPlayerHud();
        }
        if (mHiddenSubjectId == rawId) {
            visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Follow, false);
            visuals::setReplaySubject(std::nullopt);
            mHiddenSubjectId.reset();
        }
        // Direct removal bypasses packet injection; retire the same per-actor state as RemoveActor.
        updateEntityComponents(rawId, static_cast<uint16_t>(MinecraftPacketIds::RemoveActor), {});
        if (actor) {
            if (mReplayHotbars) mReplayHotbars->entries.erase(actor->getRuntimeID().rawID);
            actor->remove();
        }
    }
    if (!actorIds.empty()) refreshReplayEntityList();
    return true;
}

bool WindowsNativeEntityView::clearReplayObjectives(std::span<std::string const> objectives) {
    auto* level = mContext.replayLevel();
    if (!level) return false;
    auto& scoreboard = level->getScoreboard();
    for (auto const& name : objectives) {
        if (auto* objective = scoreboard.getObjective(name)) scoreboard.removeObjective(objective);
    }
    return true;
}

void WindowsNativeEntityView::resetForSessionEnd() {
    restoreObserverSkin();
    restoreFollowedPlayerHud();
    clearEntityVisibility();
    visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Follow, false);
    visuals::setReplaySubjectThirdPerson(false);
    visuals::setReplaySubject(std::nullopt);
    visuals::clearReplayEntityPoses();
    mHiddenSubjectId.reset();
    mFollowedPlayerId.reset();
    mObserverOriginalSkin.reset();
    mObserverSkinApplied = false;
    mFollowedHudMirror.reset();
    mReplayHotbars.reset();
    mCurrentTick = 0;
    mRecordedEntityIds.clear();
    mRecordedPlayerIds.clear();
    mEntityRenderKeys.clear();
    mHeldItemUse.clear();
    mReplayHandBobTick.clear();
    mReplayWalkAnimations.clear();

    std::scoped_lock lock(mReplayPlayersMutex, mReplayEntitiesMutex, mEntityAnchorMutex);
    mReplayPlayers.clear();
    mReplayEntities.clear();
    mEntityAnchors.clear();
    mRecorderAnchorId.reset();
}

void WindowsNativeEntityView::rememberReplayPlayer(
    std::string   uuid,
    std::string   name,
    ActorUniqueID id,
    bool          recorder
) {
    name = firstNameLine(std::move(name));
    std::lock_guard lock(mReplayPlayersMutex);
    auto&           record = mReplayPlayers[std::move(uuid)];
    record.id              = id;
    record.recorder        = recorder;
    record.present         = true;
    if (!name.empty()) record.name = std::move(name);
}

void WindowsNativeEntityView::noteReplayIdentity(std::string uuid, std::string name, ActorUniqueID id, bool recorder) {
    name = firstNameLine(std::move(name));
    std::lock_guard lock(mReplayPlayersMutex);
    auto&           record = mReplayPlayers[std::move(uuid)];
    record.id              = id;
    record.recorder        = recorder;
    if (!name.empty()) record.name = std::move(name);
}

void WindowsNativeEntityView::forgetReplayIdentity(std::string const& uuid) {
    std::lock_guard lock(mReplayPlayersMutex);
    mReplayPlayers.erase(uuid);
}

void WindowsNativeEntityView::markReplayPlayerAbsent(ActorUniqueID id) {
    std::lock_guard lock(mReplayPlayersMutex);
    for (auto& [uuid, record] : mReplayPlayers) {
        if (record.id == id) record.present = false;
    }
}

void WindowsNativeEntityView::refreshReplayPlayerRoster() {
    if (mContext.dimensionTransitionPending.load(std::memory_order_acquire)) return;
    auto const [observer, recorder] = rosterContext(mContext);
    auto* level                     = mContext.replayLevel();
    if (!level || !observer || &observer->getLevel() != level) return;

    auto const                                          dimension = observer->getDimensionId();
    std::unordered_map<std::string, ReplayPlayerRecord> live;
    auto const                                          collect = [&](Player const& player) {
        if (&player == observer || player.mRemoved || player.getDimensionId() != dimension) return;
        auto uuid = player.getUuid().asString();
        if (uuid.empty()) return;
        auto const id = player.getOrCreateUniqueID();
        live.insert_or_assign(
            std::move(uuid),
            ReplayPlayerRecord{id, firstNameLine(player.getNameTag()), recorder == id, true}
        );
    };
    for (auto const* actor : level->getRuntimeActorList()) {
        if (actor && actor->isPlayer()) collect(static_cast<Player const&>(*actor));
    }
    level->forEachPlayer([&](Player& player) {
        collect(player);
        return true;
    });

    std::lock_guard lock(mReplayPlayersMutex);
    for (auto& [uuid, record] : mReplayPlayers) record.present = live.contains(uuid);
    for (auto& [uuid, info] : live) {
        auto& record    = mReplayPlayers[uuid];
        record.id       = info.id;
        record.recorder = info.recorder;
        record.present  = true;
        // Preserve the player list identity when the server decorates the name tag.
        if (record.name.empty() || record.name == uuid) record.name = info.name.empty() ? uuid : std::move(info.name);
    }
}

void WindowsNativeEntityView::refreshReplayEntityList() {
    std::vector<ports::ReplayEntityInfo>          entities;
    std::unordered_map<int64_t, EntityAnchorMeta> anchors;
    std::optional<int64_t>                        recorderAnchorId;
    auto const [observer, recorder] = rosterContext(mContext);
    auto* level                     = mContext.replayLevel();
    if (observer && level && &observer->getLevel() == level) {
        auto const                               origin = observer->getPosition();
        std::unordered_map<int64_t, std::string> playerUuids;
        {
            std::lock_guard lock(mReplayPlayersMutex);
            for (auto const& [uuid, record] : mReplayPlayers) playerUuids.emplace(record.id.rawID, uuid);
        }
        auto const collect = [&](ActorUniqueID id) {
            auto* actor = level->fetchEntity(id, false);
            if (!actor || actor == observer || actor->mRemoved) return;
            bool const player = actor->isPlayer();
            bool const mob    = !player && actor->hasCategory(ActorCategory::Mob);
            if ((player || mob) && !actor->isAlive()) return;

            EntityAnchorMeta meta;
            meta.isRecorder = player && recorder == id;
            meta.isPlayer   = player;
            if (meta.isRecorder) recorderAnchorId = id.rawID;
            if (!player) {
                meta.eyeHeight = eyeHeight(*actor, mob);
            } else if (!meta.isRecorder) {
                if (actor->getStatusFlag(ActorFlags::Swimming) || actor->getStatusFlag(ActorFlags::Crawling)
                    || actor->getStatusFlag(ActorFlags::Gliding)) {
                    meta.postureOffsetY = -1.22f;
                } else if (actor->getStatusFlag(ActorFlags::Sneaking)) {
                    meta.postureOffsetY = -0.35f;
                }
            }
            auto const key = mEntityRenderKeys.find(id);
            if (key != mEntityRenderKeys.end()) meta.renderKey = key->second;
            else meta.renderKey = renderKeyFor(*level, id);
            auto const pose    = actorPose(*actor);
            meta.fallbackX     = pose.position.x;
            meta.fallbackY     = pose.position.y + (player ? meta.postureOffsetY : meta.eyeHeight);
            meta.fallbackZ     = pose.position.z;
            meta.fallbackYaw   = player ? pose.yaw : pose.headYaw;
            meta.fallbackPitch = pose.pitch;
            anchors.insert_or_assign(id.rawID, meta);

            ports::ReplayEntityInfo info;
            info.player   = player;
            info.mob      = mob;
            info.recorder = meta.isRecorder;
            info.filter   = static_cast<uint8_t>(visuals::replayEntityFilterCategory(*actor));
            if (!player) {
                info.choice = core::replay::makeEntityChoice(id.rawID);
            } else if (!info.recorder) {
                auto const uuid = playerUuids.find(id.rawID);
                if (uuid == playerUuids.end()) return;
                info.choice = uuid->second;
            }
            auto const& box    = actor->getAABB();
            float const height = box.max.y - box.min.y;
            info.label         = entityLabel(*actor);
            info.x             = pose.position.x;
            info.y             = player ? box.min.y : pose.position.y;
            info.z             = pose.position.z;
            info.height        = std::isfinite(height) && height > 0.0f ? height : 1.0f;
            if (!std::isfinite(info.x) || !std::isfinite(info.y) || !std::isfinite(info.z)) return;
            float const dx = info.x - origin.x;
            float const dy = info.y - origin.y;
            float const dz = info.z - origin.z;
            info.distance  = std::sqrt(dx * dx + dy * dy + dz * dz);
            entities.push_back(std::move(info));
        };

        // Include stationary actors even when they have no interpolation history.
        entities.reserve(mRecordedEntityIds.size() + 1);
        anchors.reserve(mRecordedEntityIds.size() + 1);
        for (auto const& id : mRecordedEntityIds) collect(id);
        if (recorder && !mRecordedEntityIds.contains(*recorder)) collect(*recorder);
        std::sort(entities.begin(), entities.end(), [](auto const& a, auto const& b) {
            return a.distance < b.distance;
        });
    }

    std::scoped_lock lock(mEntityAnchorMutex, mReplayEntitiesMutex);
    mEntityAnchors    = std::move(anchors);
    mRecorderAnchorId = recorderAnchorId;
    mReplayEntities   = std::move(entities);
}

} // namespace playback::platform::windows::replay
