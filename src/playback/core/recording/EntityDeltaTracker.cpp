#include "playback/core/recording/EntityDeltaTracker.h"

#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/LocalPlayerRemap.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_set>
#include <utility>

namespace playback::core::recording {
namespace {
namespace ids = core::protocol::PacketIds;
using protocol::readVarUInt;

bool validUnique(int64_t id) { return id != 0 && id != -1; }
bool validRuntime(uint64_t id) { return id != 0 && id != UINT64_MAX; }
bool isAllZero(std::string_view bytes) {
    return std::all_of(bytes.begin(), bytes.end(), [](char ch) { return ch == '\0'; });
}

bool normalize(int64_t& unique, uint64_t& runtime, protocol::LocalPlayerRemapSpec const& spec) {
    if (!validUnique(unique) || !validRuntime(runtime)) return false;
    if (unique == spec.targetUniqueId && runtime == spec.targetRuntimeId) return true;
    if (spec.sourceUniqueId == unique || spec.sourceRuntimeId == runtime) {
        if (spec.sourceUniqueId && spec.sourceUniqueId != unique) return false;
        unique  = spec.targetUniqueId;
        runtime = spec.targetRuntimeId;
        return validUnique(unique) && validRuntime(runtime);
    }
    // An already remapped pair is valid, but never let another actor claim half of it.
    return (unique == spec.targetUniqueId) == (runtime == spec.targetRuntimeId);
}

bool samePose(format::EntityMoveSample const& a, format::EntityMoveSample const& b) {
    auto near = [](float x, float y) { return std::abs(x - y) <= 0.0001f; };
    return near(a.x, b.x) && near(a.y, b.y) && near(a.z, b.z) && near(a.pitch, b.pitch) && near(a.yaw, b.yaw)
        && near(a.headYaw, b.headYaw) && near(a.bodyYaw, b.bodyYaw) && a.onGround == b.onGround
        && a.isPlayer == b.isPlayer;
}

} // namespace
std::vector<LiveActorSnapshot> filterAndNormalizeActors(
    std::vector<LiveActorSnapshot> const& rawActors,
    int32_t                               dimensionId,
    protocol::LocalPlayerRemapSpec const& spec
) {
    std::vector<LiveActorSnapshot> out;
    if (dimensionId < 0) return out;
    std::unordered_set<int64_t>  uniqueIds;
    std::unordered_set<uint64_t> runtimeIds;
    out.reserve(rawActors.size());
    for (auto const& raw : rawActors) {
        auto unique  = raw.uniqueId;
        auto runtime = raw.runtimeId;
        if (raw.dimensionId != dimensionId || !normalize(unique, runtime, spec) || uniqueIds.contains(unique)
            || runtimeIds.contains(runtime) || !std::isfinite(raw.position.x) || !std::isfinite(raw.position.y)
            || !std::isfinite(raw.position.z) || !std::isfinite(raw.pitch) || !std::isfinite(raw.yaw)
            || !std::isfinite(raw.headYaw) || (raw.bodyYaw && !std::isfinite(*raw.bodyYaw))
            || (!raw.alive && unique != spec.targetUniqueId))
            continue;
        uniqueIds.insert(unique);
        runtimeIds.insert(runtime);
        auto& actor     = out.emplace_back(raw);
        actor.uniqueId  = unique;
        actor.runtimeId = runtime;
        if (unique == spec.targetUniqueId) actor.isPlayer = true;
    }
    return out;
}

void EntityDeltaTracker::Dimension::erase(int64_t id) {
    auto it = actors.find(id);
    if (it == actors.end()) return;
    byRuntime.erase(it->second.runtimeId);
    actors.erase(it);
}

EntityDeltaTracker::Dimension& EntityDeltaTracker::select(int32_t current, std::optional<int32_t> staged) {
    if (!staged) {
        mActiveId = current;
        return mDimensions[current];
    }
    if (staged != mStagedId) {
        mStaged   = {};
        mStagedId = staged;
    }
    return mStaged;
}

void EntityDeltaTracker::observePersistentUpdates(
    int32_t                                         current,
    std::vector<format::PersistentBlockUpdateEntry> blocks,
    std::vector<format::PersistentItemUpdateEntry>  items,
    protocol::LocalPlayerRemapSpec const&           spec,
    std::optional<int32_t>                          staged
) {
    if (staged.value_or(current) < 0) return;
    auto& dim = select(current, staged);
    for (auto& block : blocks) dim.blocks.push_back(std::move(block));
    for (auto& item : items) {
        if (!item.actorUniqueId && validRuntime(item.actorRuntimeId)) {
            if (item.actorRuntimeId == spec.sourceRuntimeId || item.actorRuntimeId == spec.targetRuntimeId) {
                item.actorUniqueId  = spec.targetUniqueId;
                item.actorRuntimeId = spec.targetRuntimeId;
            } else if (auto it = dim.byRuntime.find(item.actorRuntimeId); it != dim.byRuntime.end())
                item.actorUniqueId = it->second;
            else {
                dim.items.push_back(std::move(item));
                continue;
            }
        }
        if (normalize(item.actorUniqueId, item.actorRuntimeId, spec)) dim.items.push_back(std::move(item));
    }
}

void EntityDeltaTracker::observePacket(
    uint16_t                              id,
    std::string_view                      bytes,
    int32_t                               current,
    protocol::LocalPlayerRemapSpec const& spec,
    std::optional<int32_t>                staged
) {
    if (staged.value_or(current) < 0) return;
    if (id != ids::AddActor && id != ids::AddItemActor && id != ids::AddPlayer && id != ids::RemoveActor
        && id != ids::MoveAbsoluteActor && id != ids::MoveDeltaActor && id != ids::MovePlayer
        && id != ids::PlayerEquipment && id != ids::MobArmorEquipment)
        return;
    auto&   dim = select(current, staged);
    int64_t unique{};
    if (id == ids::AddPlayer) {
        if (bytes.size() < 16) return;
        bytes.remove_prefix(16);
        auto nameLength = readVarUInt(bytes);
        if (!nameLength || *nameLength > bytes.size()) return;
        bytes.remove_prefix(static_cast<size_t>(*nameLength));
    } else if (id == ids::AddActor || id == ids::AddItemActor || id == ids::RemoveActor) {
        auto encoded = readVarUInt(bytes);
        if (!encoded) return;
        unique = static_cast<int64_t>(*encoded >> 1) ^ -static_cast<int64_t>(*encoded & 1);
        if (!validUnique(unique)) return;
        if (id == ids::RemoveActor) {
            remapUniqueIdIfMatches(unique, spec);
            if (bytes.empty()) dim.erase(unique);
            return;
        }
    }
    auto decoded = readVarUInt(bytes);
    if (!decoded || !validRuntime(*decoded)) return;
    uint64_t runtime = *decoded;
    if (id == ids::AddPlayer) {
        // AddPlayer's header only identifies a runtime. Never invent a remote unique ID.
        if (spec.sourceRuntimeId == runtime || spec.targetRuntimeId == runtime) {
            unique  = spec.targetUniqueId;
            runtime = spec.targetRuntimeId;
        } else if (auto it = dim.byRuntime.find(runtime); it != dim.byRuntime.end()) unique = it->second;
        else {
            dim.observedPlayers.insert(runtime);
            return;
        }
    }
    if (unique) {
        if (!normalize(unique, runtime, spec)) return;
        dim.erase(unique);
        if (auto it = dim.byRuntime.find(runtime); it != dim.byRuntime.end()) dim.erase(it->second);
        dim.byRuntime[runtime] = unique;
        dim.actors[unique]     = {runtime, std::nullopt};
        return;
    }
    remapRuntimeIdIfMatches(runtime, spec);
    auto it = dim.byRuntime.find(runtime);
    if (it == dim.byRuntime.end()) return;
    unique = it->second;
    if (id == ids::PlayerEquipment || id == ids::MobArmorEquipment) {
        // Only empty descriptors are portable without the native item registry and NBT writer.
        // Accept both ManualOnly (1B/slot) and Bedrock 1.26.6x CerealOnly (8B/slot) empty layouts.
        using Slot = format::PersistentItemSlotKind;
        if (id == ids::PlayerEquipment
            && ((bytes.size() == 4 && bytes.front() == 0)
                || (bytes.size() == 11 && isAllZero(bytes.substr(0, 8))))) {
            if (bytes.back() == 0 || bytes.back() == 119)
                dim.items.push_back({unique, runtime, bytes.back() == 0 ? Slot::MainHand : Slot::Offhand, false, {}});
        } else if (id == ids::MobArmorEquipment && (bytes.size() == 5 || bytes.size() == 40) && isAllZero(bytes)) {
            for (auto slot : {Slot::ArmorHead, Slot::ArmorChest, Slot::ArmorLegs, Slot::ArmorFeet, Slot::ArmorBody})
                dim.items.push_back({unique, runtime, slot, false, {}});
        }
        return;
    }
    auto& lastMove = dim.actors.at(unique).lastMove;
    if (id == ids::MoveDeltaActor) {
        // Modern MoveActorDelta carries absolute values for the axes selected by its little-endian mask.
        if (!lastMove || bytes.size() < 2) return;
        unsigned const flags = static_cast<uint8_t>(bytes[0]) | (static_cast<uint8_t>(bytes[1]) << 8);
        bytes.remove_prefix(2);
        auto     move = *lastMove;
        unsigned bit  = 1;
        for (auto* value : {&move.x, &move.y, &move.z, &move.pitch, &move.yaw, &move.headYaw}) {
            if (flags & bit) {
                if (bit < 8) {
                    if (bytes.size() < 4) return;
                    *value = *protocol::readFloat(bytes);
                } else {
                    if (bytes.empty()) return;
                    *value = static_cast<int8_t>(bytes.front()) * (360.0f / 256.0f);
                    bytes.remove_prefix(1);
                }
            }
            bit <<= 1;
        }
        move.bodyYaw  = move.yaw;
        move.onGround = (flags & 64) != 0;
        if (bytes.empty() && protocol::isValidMoveSample(move)) lastMove = move;
        return;
    }
    format::EntityMoveSample move{};
    move.actorUniqueId = unique;
    move.isPlayer      = id == ids::MovePlayer;
    if (move.isPlayer) {
        if (bytes.size() < 26) return;
    } else {
        if (bytes.size() != 16) return;
        move.onGround = (bytes.front() & 1) != 0;
        bytes.remove_prefix(1);
    }
    move.x = *protocol::readFloat(bytes);
    move.y = *protocol::readFloat(bytes);
    move.z = *protocol::readFloat(bytes);
    if (move.isPlayer) {
        move.pitch    = *protocol::readFloat(bytes);
        move.yaw      = *protocol::readFloat(bytes);
        move.headYaw  = *protocol::readFloat(bytes);
        move.onGround = bytes[1] != 0;
    } else {
        constexpr float scale = 360.0f / 256.0f;
        move.pitch            = static_cast<int8_t>(bytes[0]) * scale;
        move.yaw              = static_cast<int8_t>(bytes[1]) * scale;
        move.headYaw          = static_cast<int8_t>(bytes[2]) * scale;
    }
    move.bodyYaw = move.yaw;
    if (protocol::isValidMoveSample(move)) lastMove = move;
}

void EntityDeltaTracker::promoteStaged(int32_t confirmed) {
    if (confirmed < 0) {
        discardStaged();
        return;
    }
    // Confirmation ends the old dimension's lifetime, including any undrained equipment.
    std::erase_if(mDimensions, [&](auto const& entry) { return entry.first != confirmed; });
    if (mStagedId == confirmed) {
        auto& current = mDimensions[confirmed];
        mStaged.observedPlayers.merge(current.observedPlayers);
        for (auto& block : current.blocks) mStaged.blocks.push_back(std::move(block));
        for (auto& item : current.items) mStaged.items.push_back(std::move(item));
        for (auto& [id, actor] : current.actors) {
            mStaged.erase(id);
            auto it = mStaged.byRuntime.find(actor.runtimeId);
            if (it != mStaged.byRuntime.end()) mStaged.erase(it->second);
            mStaged.byRuntime[actor.runtimeId] = id;
            mStaged.actors.emplace(id, std::move(actor));
        }
        current = std::move(mStaged);
    }
    mActiveId = confirmed;
    discardStaged();
}

void EntityDeltaTracker::discardStaged(std::optional<int32_t> only) {
    if (only && only != mStagedId) return;
    mStagedId.reset();
    mStaged = {};
}

void EntityDeltaTracker::clear() {
    mDimensions.clear();
    mActiveId.reset();
    discardStaged();
}

RecordingTickDelta EntityDeltaTracker::collectDelta(
    std::vector<LiveActorSnapshot> const& actors,
    int32_t                               dimensionId,
    LivePoseSample const*                 pose,
    protocol::LocalPlayerRemapSpec const& spec
) {
    RecordingTickDelta out;
    if (dimensionId < 0) return out;
    mActiveId      = dimensionId;
    auto&     dim  = mDimensions[dimensionId];
    auto      live = filterAndNormalizeActors(actors, dimensionId, spec);
    Dimension next;
    next.actors.reserve(live.size());
    next.byRuntime.reserve(live.size());
    std::vector<format::SerializedPacket> spawns;
    for (auto& actor : live) {
        auto const&              p = actor.position;
        format::EntityMoveSample move{
            actor.uniqueId,
            p.x,
            p.y,
            p.z,
            actor.pitch,
            actor.yaw,
            actor.headYaw,
            actor.bodyYaw.value_or(actor.yaw),
            actor.onGround,
            actor.isPlayer
        };
        if (pose && pose->valid && actor.uniqueId == spec.targetUniqueId) {
            if (pose->positionValid()) {
                move.x = pose->x;
                move.y = pose->y;
                move.z = pose->z;
            }
            if (pose->rotationValid()) {
                move.pitch = pose->pitch;
                move.yaw = move.headYaw = move.bodyYaw = pose->yaw;
            }
            if (pose->hasGrounded) move.onGround = pose->onGround;
        }
        auto const previous             = dim.actors.find(actor.uniqueId);
        auto&      entry                = next.actors[actor.uniqueId];
        entry.runtimeId                 = actor.runtimeId;
        next.byRuntime[actor.runtimeId] = actor.uniqueId;
        if (previous != dim.actors.end() && previous->second.runtimeId == actor.runtimeId)
            entry.lastMove = previous->second.lastMove;
        else if (actor.spawnPacket && !actor.spawnPacket->payload.empty()
                 && !dim.observedPlayers.contains(actor.runtimeId)) {
            auto id = actor.spawnPacket->packetId;
            if (id == ids::AddActor || id == ids::AddItemActor || id == ids::AddPlayer)
                spawns.push_back(std::move(*actor.spawnPacket));
        }
        // Retain the last emitted pose so repeated sub-epsilon steps accumulate.
        if (protocol::isValidMoveSample(move) && (!entry.lastMove || !samePose(*entry.lastMove, move))) {
            entry.lastMove = move;
            out.entityMoves.push_back(move);
        }
    }
    std::vector<int64_t> removed;
    for (auto const& [id, actor] : dim.actors) {
        auto it = next.actors.find(id);
        if (it == next.actors.end() || it->second.runtimeId != actor.runtimeId) removed.push_back(id);
    }
    std::ranges::sort(removed);
    for (auto id : removed) out.packets.push_back(protocol::encodeRemoveActorPacket(id));
    for (auto& spawn : spawns) out.packets.push_back(std::move(spawn));
    next.blocks = std::move(dim.blocks);
    next.items  = std::move(dim.items);
    dim         = std::move(next);
    return out;
}

RecordingTickDelta EntityDeltaTracker::drainPersistentUpdates() {
    RecordingTickDelta out;
    if (mActiveId) {
        auto& dim = mDimensions[*mActiveId];
        out.persistentItemUpdates.swap(dim.items);
        out.persistentBlockUpdates.swap(dim.blocks);
        if (!out.persistentBlockUpdates.empty()) out.persistentBlockDimension = mActiveId;
    }
    return out;
}

} // namespace playback::core::recording
