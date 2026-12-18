#include "playback/platform/android/mc/EntityDeltaState.h"

#include "playback/core/protocol/PacketIds.h"

#include <bit>
#include <cmath>
#include <string>
#include <unordered_set>
#include <utility>

namespace playback::platform::android::mc {
namespace {
namespace ids = core::protocol::PacketIds;

bool validUnique(int64_t id) { return id != 0 && id != -1; }
bool validRuntime(uint64_t id) { return id != 0 && id != UINT64_MAX; }

bool normalize(int64_t& unique, uint64_t& runtime, game::LocalPlayerRemapData const& spec) {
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

bool samePose(game::EntityMoveSampleData const& a, game::EntityMoveSampleData const& b) {
    auto near = [](float x, float y) { return std::abs(x - y) <= 0.0001f; };
    return near(a.x, b.x) && near(a.y, b.y) && near(a.z, b.z) && near(a.pitch, b.pitch) && near(a.yaw, b.yaw)
        && near(a.headYaw, b.headYaw);
}

void appendVarUInt(std::string& bytes, uint64_t value) {
    while (value >= 128) {
        bytes.push_back(static_cast<char>((value & 127) | 128));
        value >>= 7;
    }
    bytes.push_back(static_cast<char>(value));
}

std::optional<uint64_t> readVarUInt(std::string_view& bytes) {
    uint64_t value{};
    for (unsigned shift = 0; shift < 64 && !bytes.empty(); shift += 7) {
        auto const byte = static_cast<uint8_t>(bytes.front());
        bytes.remove_prefix(1);
        if (shift == 63 && byte > 1) return std::nullopt;
        value |= uint64_t{byte & 127u} << shift;
        if (!(byte & 128)) return value;
    }
    return std::nullopt;
}

void appendFloat(std::string& bytes, float value) {
    auto bits = std::bit_cast<uint32_t>(value);
    for (unsigned i = 0; i < 32; i += 8) bytes.push_back(static_cast<char>(bits >> i));
}

float readFloat(std::string_view& bytes) {
    uint32_t bits{};
    for (unsigned i = 0; i < 4; ++i) bits |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[i])) << (8 * i);
    bytes.remove_prefix(4);
    return std::bit_cast<float>(bits);
}
} // namespace

uint8_t quantizeAngleByte(float degrees) noexcept {
    if (!std::isfinite(degrees)) return 0;
    float const steps = std::floor(std::fmod(degrees, 360.0f) * 256.0f / 360.0f);
    return static_cast<uint8_t>(static_cast<int>(steps));
}

bool isValidMoveSample(game::EntityMoveSampleData const& s) noexcept {
    return validUnique(s.actorUniqueId) && std::isfinite(s.x) && std::isfinite(s.y) && std::isfinite(s.z)
        && std::isfinite(s.pitch) && std::isfinite(s.yaw) && std::isfinite(s.headYaw) && std::isfinite(s.bodyYaw);
}

game::SerializedPacketData encodeRemoveActorPacket(int64_t id) {
    if (!validUnique(id)) return {};
    game::SerializedPacketData packet{ids::RemoveActor, {}};
    appendVarUInt(packet.payload, (static_cast<uint64_t>(id) << 1) ^ (id < 0 ? UINT64_MAX : 0));
    return packet;
}

game::SerializedPacketData encodeMoveActorAbsolutePacket(game::EntityMoveSampleData const& s, uint64_t runtimeId) {
    if (!isValidMoveSample(s) || !validRuntime(runtimeId)) return {};
    game::SerializedPacketData packet{ids::MoveAbsoluteActor, {}};
    auto&                      bytes = packet.payload;
    appendVarUInt(bytes, runtimeId);
    bytes.push_back(s.onGround ? 1 : 0);
    appendFloat(bytes, s.x);
    appendFloat(bytes, s.y);
    appendFloat(bytes, s.z);
    for (float angle : {s.pitch, s.yaw, s.headYaw}) bytes.push_back(static_cast<char>(quantizeAngleByte(angle)));
    return packet;
}

std::vector<game::LiveActorSnapshot> filterAndNormalizeActors(
    std::vector<game::LiveActorSnapshot> const& rawActors,
    int32_t                                     dimensionId,
    game::LocalPlayerRemapData const&           spec
) {
    std::vector<game::LiveActorSnapshot> out;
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
            || !std::isfinite(raw.headYaw))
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

void EntityDeltaTracker::observePacket(
    uint16_t                          id,
    std::string_view                  bytes,
    int32_t                           current,
    game::LocalPlayerRemapData const& spec,
    std::optional<int32_t>            staged
) {
    if (staged.value_or(current) < 0) return;
    if (id != ids::AddActor && id != ids::AddItemActor && id != ids::AddPlayer && id != ids::RemoveActor
        && id != ids::MoveAbsoluteActor && id != ids::MoveDeltaActor && id != ids::MovePlayer
        && id != ids::PlayerEquipment && id != ids::MobArmorEquipment)
        return;
    if (staged && staged != mStagedId) {
        mStaged   = {};
        mStagedId = staged;
    }
    if (!staged) mActiveId = current;
    auto&   dim = staged ? mStaged : mDimensions[current];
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
            if (bytes.empty()) dim.erase(spec.sourceUniqueId == unique ? spec.targetUniqueId : unique);
            return;
        }
    }
    auto decoded = readVarUInt(bytes);
    if (!decoded || !validRuntime(*decoded)) return;
    uint64_t runtime = *decoded;
    if (id == ids::AddPlayer) {
        // AddPlayer's header only identifies a runtime. Never invent a remote unique ID.
        if (spec.sourceRuntimeId == runtime || spec.targetRuntimeId == runtime) unique = spec.targetUniqueId;
        else if (auto it = dim.byRuntime.find(runtime); it != dim.byRuntime.end()) unique = it->second;
        else return;
    }
    if (unique) {
        if (!normalize(unique, runtime, spec)) return;
        dim.erase(unique);
        if (auto it = dim.byRuntime.find(runtime); it != dim.byRuntime.end()) dim.erase(it->second);
        dim.byRuntime[runtime] = unique;
        dim.actors[unique]     = {runtime, std::nullopt};
        return;
    }
    if (spec.sourceRuntimeId == runtime) runtime = spec.targetRuntimeId;
    auto it = dim.byRuntime.find(runtime);
    if (it == dim.byRuntime.end()) return;
    unique = it->second;
    if (id == ids::PlayerEquipment || id == ids::MobArmorEquipment) {
        // Only empty descriptors are portable without the native item registry and NBT writer.
        using Slot = game::PersistentItemSlotKind;
        if (id == ids::PlayerEquipment && bytes.size() == 4 && bytes.front() == 0) {
            if (bytes.back() == 0 || bytes.back() == 119)
                dim.items.push_back({unique, runtime, bytes.back() == 0 ? Slot::MainHand : Slot::Offhand, false, {}});
        } else if (id == ids::MobArmorEquipment && bytes == std::string_view("\0\0\0\0\0", 5)) {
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
                    *value = readFloat(bytes);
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
        if (bytes.empty() && isValidMoveSample(move)) lastMove = move;
        return;
    }
    game::EntityMoveSampleData move{};
    move.actorUniqueId = unique;
    move.isPlayer      = id == ids::MovePlayer;
    if (move.isPlayer) {
        if (bytes.size() < 26) return;
    } else {
        if (bytes.size() != 16) return;
        move.onGround = (bytes.front() & 1) != 0;
        bytes.remove_prefix(1);
    }
    move.x = readFloat(bytes);
    move.y = readFloat(bytes);
    move.z = readFloat(bytes);
    if (move.isPlayer) {
        move.pitch    = readFloat(bytes);
        move.yaw      = readFloat(bytes);
        move.headYaw  = readFloat(bytes);
        move.onGround = bytes[1] != 0;
    } else {
        constexpr float scale = 360.0f / 256.0f;
        move.pitch            = static_cast<int8_t>(bytes[0]) * scale;
        move.yaw              = static_cast<int8_t>(bytes[1]) * scale;
        move.headYaw          = static_cast<int8_t>(bytes[2]) * scale;
    }
    move.bodyYaw = move.yaw;
    if (isValidMoveSample(move)) lastMove = move;
}

void EntityDeltaTracker::promoteStaged(int32_t confirmed) {
    if (confirmed < 0) {
        discardStaged();
        return;
    }
    // Confirmation ends the old dimension's lifetime, including any undrained equipment.
    if (mActiveId && *mActiveId != confirmed) mDimensions.erase(*mActiveId);
    if (mStagedId == confirmed) mDimensions[confirmed] = std::move(mStaged);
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

game::RecordingTickDeltaData EntityDeltaTracker::collectDelta(
    std::vector<game::LiveActorSnapshot> const& actors,
    int32_t                                     dimensionId,
    game::ActorPoseSample const*                pose,
    game::LocalPlayerRemapData const&           spec
) {
    game::RecordingTickDeltaData out;
    if (dimensionId < 0) return out;
    mActiveId      = dimensionId;
    auto&     dim  = mDimensions[dimensionId];
    auto      live = filterAndNormalizeActors(actors, dimensionId, spec);
    Dimension next;
    next.actors.reserve(live.size());
    next.byRuntime.reserve(live.size());
    for (auto const& actor : live) {
        auto const&                p = actor.position;
        game::EntityMoveSampleData move{
            actor.uniqueId,
            p.x,
            p.y,
            p.z,
            actor.pitch,
            actor.yaw,
            actor.headYaw,
            actor.yaw,
            false,
            actor.isPlayer
        };
        if (pose && pose->valid && actor.uniqueId == spec.targetUniqueId) {
            if (pose->hasPosition) {
                move.x = pose->x;
                move.y = pose->y;
                move.z = pose->z;
            }
            if (pose->hasRotation) {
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
        // Retain the last emitted pose so repeated sub-epsilon steps accumulate.
        if (isValidMoveSample(move) && (!entry.lastMove || !samePose(*entry.lastMove, move))) {
            entry.lastMove = move;
            out.entityMoves.push_back(move);
        }
    }
    for (auto const& [id, actor] : dim.actors) {
        if (!next.actors.contains(id)) out.packets.push_back(encodeRemoveActorPacket(id));
    }
    next.items = std::move(dim.items);
    dim        = std::move(next);
    return out;
}

game::RecordingTickDeltaData EntityDeltaTracker::drainPersistentUpdates() {
    game::RecordingTickDeltaData out;
    if (mActiveId) out.persistentItemUpdates.swap(mDimensions[*mActiveId].items);
    return out;
}

} // namespace playback::platform::android::mc
