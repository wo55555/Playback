#include "playback/core/replay/ReplayEntityRoster.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/ports/PacketCodec.h"

#include <algorithm>
#include <array>
#include <bit>
#include <utility>

namespace playback::core::replay {

namespace {

constexpr uint8_t kFilterPlayers = 0;
constexpr uint8_t kFilterOther   = 6;

[[nodiscard]] std::string makeEntityChoice(int64_t uniqueId) { return "entity:" + std::to_string(uniqueId); }

} // namespace

std::size_t ReplayEntityRoster::UuidHash::operator()(std::array<uint8_t, 16> const& uuid) const noexcept {
    auto const [lo, hi]  = std::bit_cast<std::array<uint64_t, 2>>(uuid);
    uint64_t const mixed = lo ^ (hi * 0x9e3779b97f4a7c15ull);
    return static_cast<std::size_t>(mixed ^ (mixed >> 32));
}

ReplayEntityRoster& ReplayEntityRoster::operator=(ReplayEntityRoster other) noexcept {
    // Checkpoints carry old bindings, but the live roster owns the revision clock.
    mEntities.swap(other.mEntities);
    mUuidToUniqueId.swap(other.mUuidToUniqueId);
    mPlayerListByUuid.swap(other.mPlayerListByUuid);
    restoreRevisionAtLeast(other.mBindingRevision);
    return *this;
}

void ReplayEntityRoster::restoreRevisionAtLeast(uint64_t minRevision) noexcept {
    mBindingRevision = std::max(mBindingRevision, minRevision);
    bumpBindingRevision();
}

void ReplayEntityRoster::clear() noexcept {
    mEntities.clear();
    mUuidToUniqueId.clear();
    mPlayerListByUuid.clear();
    bumpBindingRevision();
}

void ReplayEntityRoster::observePacket(
    uint16_t         packetId,
    std::string_view payload,
    bool             isLocalPlayer,
    PlayerChoices*   choices
) {
    switch (packetId) {
    case protocol::PacketIds::StartGame:
        handleStartGame(payload, isLocalPlayer);
        break;
    case protocol::PacketIds::PlayerList:
        handlePlayerList(payload, choices);
        break;
    case protocol::PacketIds::AddPlayer:
        handleAddPlayer(payload, isLocalPlayer, choices);
        break;
    case protocol::PacketIds::AddActor:
        handleAddActor(payload);
        break;
    case protocol::PacketIds::AddItemActor:
    case protocol::PacketIds::AddPainting: {
        auto const ids = packetId == protocol::PacketIds::AddItemActor ? ports::packetCodec().parseAddItemActor(payload)
                                                                       : ports::packetCodec().parseAddPainting(payload);
        if (ids) observeSimpleActorSpawn(ids->uniqueId, ids->runtimeId, packetId);
        break;
    }
    case protocol::PacketIds::RemoveActor:
        handleRemoveActor(payload, choices);
        break;
    default:
        break;
    }
}

void ReplayEntityRoster::handleStartGame(std::string_view payload, bool isLocalPlayer) {
    auto const identity = ports::packetCodec().parseStartGameIdentity(payload);
    if (!identity) {
        return;
    }

    int64_t const  uid   = isLocalPlayer ? protocol::kRecordedPlayerUniqueId : identity->entityUniqueId;
    uint64_t const rid   = isLocalPlayer ? protocol::kRecordedPlayerRuntimeId : identity->runtimeId;
    bool const     local = isLocalPlayer || uid == protocol::kRecordedPlayerUniqueId;

    auto& entry = mEntities[uid];
    if (!entry.isPlayer || !entry.hasResolvedUniqueId || entry.runtimeId != rid
        || entry.isRecordedLocalPlayer != local) {
        bumpBindingRevision();
    }
    entry.uniqueId              = uid;
    entry.runtimeId             = rid;
    entry.x                     = identity->x;
    entry.y                     = identity->y;
    entry.z                     = identity->z;
    entry.pitch                 = identity->pitch;
    entry.yaw                   = identity->yaw;
    entry.headYaw               = identity->yaw;
    entry.height                = 1.8f;
    entry.isPlayer              = true;
    entry.isRecordedLocalPlayer = local;
    entry.hasResolvedUniqueId   = true;
    entry.hasPosition           = true;
}

void ReplayEntityRoster::handlePlayerList(std::string_view payload, PlayerChoices* choices) {
    std::vector<ports::PlayerListEntrySummary> entries;
    if (!ports::packetCodec().parsePlayerListEntries(payload, entries)) {
        return;
    }
    for (auto& summary : entries) {
        if (!protocol::isNonZeroUuid(summary.uuid)) {
            continue;
        }
        if (summary.isRemove) {
            auto const erased        = mUuidToUniqueId.erase(summary.uuid);
            auto const removedChoice = choices && choices->erase(protocol::formatUuidString(summary.uuid));
            if (mPlayerListByUuid.erase(summary.uuid) || erased || removedChoice) bumpBindingRevision();
            continue;
        }

        auto const uuid     = summary.uuid;
        auto const uniqueId = summary.uniqueId;
        auto const name     = summary.name;

        auto const previous = mUuidToUniqueId.find(uuid);
        // A list refresh can replace a runtime fallback, but never the recorded-local binding.
        if (previous != mUuidToUniqueId.end() && previous->second == protocol::kRecordedPlayerUniqueId
            && uniqueId != protocol::kRecordedPlayerUniqueId) {
            continue;
        }
        bool changed = previous == mUuidToUniqueId.end() || previous->second != uniqueId;
        if (choices) {
            auto [it, inserted] = choices->try_emplace(protocol::formatUuidString(uuid), uniqueId);
            changed             = changed || inserted || it->second != uniqueId;
            it->second          = uniqueId;
        }
        mUuidToUniqueId.insert_or_assign(uuid, uniqueId);
        mPlayerListByUuid.insert_or_assign(uuid, std::move(summary));

        // Reconcile any earlier AddPlayer that arrived before PlayerList and used runtimeId as a fallback key.
        std::optional<int64_t> oldKeyToMove;
        for (auto const& [existingKey, existing] : mEntities) {
            if (!existing.isRecordedLocalPlayer && existing.isPlayer && existing.uuid == uuid
                && existingKey != uniqueId) {
                oldKeyToMove = existingKey;
                break;
            }
        }
        if (oldKeyToMove.has_value()) {
            auto node = mEntities.extract(*oldKeyToMove);
            if (!node.empty()) {
                changed                           = true;
                node.key()                        = uniqueId;
                node.mapped().uniqueId            = uniqueId;
                node.mapped().hasResolvedUniqueId = true;
                if (node.mapped().name.empty() && !name.empty()) {
                    node.mapped().name = name;
                }
                auto insertRes = mEntities.insert(std::move(node));
                if (!insertRes.inserted) {
                    // Target uniqueId already existed; keep existing entry updated with resolved metadata.
                    auto& it = insertRes.position;
                    if (insertRes.node.mapped().spawnPacketId && !it->second.isRecordedLocalPlayer) {
                        it->second.spawnPacketId = insertRes.node.mapped().spawnPacketId;
                        it->second.runtimeId     = insertRes.node.mapped().runtimeId;
                    }
                    it->second.uuid                = uuid;
                    it->second.isPlayer            = true;
                    it->second.hasResolvedUniqueId = true;
                    if (it->second.name.empty() && !name.empty()) {
                        it->second.name = name;
                    }
                }
            }
        } else if (auto it = mEntities.find(uniqueId); it != mEntities.end()) {
            changed = changed || it->second.uuid != uuid || !it->second.isPlayer || !it->second.hasResolvedUniqueId;
            it->second.uuid                = uuid;
            it->second.isPlayer            = true;
            it->second.hasResolvedUniqueId = true;
            if (it->second.name.empty() && !name.empty()) {
                it->second.name = name;
            }
        }
        if (changed) bumpBindingRevision();
    }
}

void ReplayEntityRoster::handleAddPlayer(std::string_view payload, bool isLocalPlayer, PlayerChoices* choices) {
    auto header = ports::packetCodec().parseAddPlayerHeader(payload);
    if (!header) {
        return;
    }

    bool const local = isLocalPlayer || header->runtimeId == protocol::kRecordedPlayerRuntimeId;

    int64_t  uniqueId  = 0;
    uint64_t runtimeId = header->runtimeId;
    bool     resolved  = false;

    if (local) {
        uniqueId  = protocol::kRecordedPlayerUniqueId;
        runtimeId = protocol::kRecordedPlayerRuntimeId;
        resolved  = true;
    } else if (protocol::isNonZeroUuid(header->uuid)) {
        if (auto const it = mUuidToUniqueId.find(header->uuid); it != mUuidToUniqueId.end()) {
            if (it->second == protocol::kRecordedPlayerUniqueId) {
                return;
            }
            uniqueId = it->second;
            resolved = true;
        } else {
            uniqueId = static_cast<int64_t>(header->runtimeId);
        }
    } else {
        uniqueId = static_cast<int64_t>(header->runtimeId);
    }

    bool changed = false;
    if (choices && protocol::isNonZeroUuid(header->uuid)) {
        // Use the same resolved ID for the UI and actor table, even when the list arrived before the spawn.
        auto [it, inserted] = choices->try_emplace(protocol::formatUuidString(header->uuid), uniqueId);
        changed             = inserted || it->second != uniqueId;
        if (!inserted && it->second != uniqueId) {
            auto const old = mEntities.find(it->second);
            if (old != mEntities.end() && !old->second.hasResolvedUniqueId && old->second.uuid == header->uuid) {
                mEntities.erase(old);
            }
            it->second = uniqueId;
        }
    }
    auto& entry = mEntities[uniqueId];
    changed     = changed || entry.spawnPacketId != protocol::PacketIds::AddPlayer || entry.runtimeId != runtimeId
           || entry.uuid != header->uuid || entry.isRecordedLocalPlayer != local
           || entry.hasResolvedUniqueId != resolved;
    entry.uniqueId  = uniqueId;
    entry.runtimeId = runtimeId;
    entry.uuid      = header->uuid;
    entry.name      = std::move(header->name);
    if (entry.name.empty() && protocol::isNonZeroUuid(entry.uuid)) {
        if (auto const plIt = mPlayerListByUuid.find(entry.uuid); plIt != mPlayerListByUuid.end()) {
            entry.name = plIt->second.name;
        }
    }
    entry.x                     = header->x;
    entry.y                     = header->y;
    entry.z                     = header->z;
    entry.pitch                 = header->pitch;
    entry.yaw                   = header->yaw;
    entry.headYaw               = header->headYaw;
    entry.height                = 1.8f;
    entry.isPlayer              = true;
    entry.isRecordedLocalPlayer = local;
    entry.hasResolvedUniqueId   = resolved;
    entry.hasPosition           = true;
    entry.spawnPacketId         = protocol::PacketIds::AddPlayer;

    if (local && protocol::isNonZeroUuid(entry.uuid)) {
        auto const previous = mUuidToUniqueId.find(entry.uuid);
        changed             = changed || previous == mUuidToUniqueId.end() || previous->second != uniqueId;
        mUuidToUniqueId.insert_or_assign(entry.uuid, uniqueId);
    }
    if (changed) bumpBindingRevision();
}

void ReplayEntityRoster::handleAddActor(std::string_view payload) {
    auto header = ports::packetCodec().parseAddActorHeader(payload);
    if (!header) {
        return;
    }

    observeSimpleActorSpawn(header->uniqueId, header->runtimeId, protocol::PacketIds::AddActor);
    auto& entry       = mEntities.at(header->uniqueId);
    entry.actorType   = std::move(header->actorType);
    entry.x           = header->x;
    entry.y           = header->y;
    entry.z           = header->z;
    entry.pitch       = header->pitch;
    entry.yaw         = header->yaw;
    entry.headYaw     = header->headYaw;
    entry.hasPosition = true;
}

void ReplayEntityRoster::observeSimpleActorSpawn(int64_t uniqueId, uint64_t runtimeId, uint16_t packetId) {
    auto& entry = mEntities[uniqueId];
    if (entry.spawnPacketId == packetId && entry.runtimeId == runtimeId && !entry.isPlayer) return;

    entry                     = {};
    entry.uniqueId            = uniqueId;
    entry.runtimeId           = runtimeId;
    entry.height              = 1.5f;
    entry.hasResolvedUniqueId = true;
    entry.spawnPacketId       = packetId;
    if (packetId == protocol::PacketIds::AddItemActor) entry.actorType = "minecraft:item";
    if (packetId == protocol::PacketIds::AddPainting) entry.actorType = "minecraft:painting";
    bumpBindingRevision();
}

void ReplayEntityRoster::handleRemoveActor(std::string_view payload, PlayerChoices* choices) {
    auto const uid = ports::packetCodec().parseRemoveActorUniqueId(payload);
    if (!uid) {
        return;
    }
    if (choices) {
        auto const actor = mEntities.find(*uid);
        if (actor != mEntities.end() && !actor->second.hasResolvedUniqueId
            && protocol::isNonZeroUuid(actor->second.uuid)) {
            auto const choice = choices->find(protocol::formatUuidString(actor->second.uuid));
            if (choice != choices->end() && choice->second == *uid) choices->erase(choice);
        }
    }
    observeActorRemoval(*uid);
}

void ReplayEntityRoster::observeActorRemoval(int64_t uniqueId) {
    if (mEntities.erase(uniqueId)) bumpBindingRevision();
}

void ReplayEntityRoster::observeEntityMoves(std::span<format::EntityMoveSample const> samples) {
    for (auto const& sample : samples) {
        auto it = mEntities.find(sample.actorUniqueId);
        if (it == mEntities.end()) {
            if (sample.actorUniqueId != protocol::kRecordedPlayerUniqueId) {
                continue;
            }
            auto& entry                 = mEntities[sample.actorUniqueId];
            entry.uniqueId              = protocol::kRecordedPlayerUniqueId;
            entry.runtimeId             = protocol::kRecordedPlayerRuntimeId;
            entry.height                = 1.8f;
            entry.isPlayer              = true;
            entry.isRecordedLocalPlayer = true;
            entry.hasResolvedUniqueId   = true;
            it                          = mEntities.find(sample.actorUniqueId);
            bumpBindingRevision();
        }

        auto&      entry    = it->second;
        bool const isPlayer = sample.isPlayer || entry.isPlayer || isKnownPlayer(sample.actorUniqueId);
        entry.x             = sample.x;
        entry.y             = isPlayer ? (sample.y - core::camera::kPlayerEyeHeight) : sample.y;
        entry.z             = sample.z;
        entry.pitch         = sample.pitch;
        entry.yaw           = sample.yaw;
        entry.headYaw       = sample.headYaw;
        entry.hasPosition   = true;
        if (sample.isPlayer && !entry.isPlayer) {
            entry.isPlayer = true;
            entry.height   = 1.8f;
            bumpBindingRevision();
        }
    }
}

std::optional<uint64_t> ReplayEntityRoster::resolveRuntimeId(int64_t uniqueId) const noexcept {
    auto const it = mEntities.find(uniqueId);
    if (it == mEntities.end()) {
        return std::nullopt;
    }
    return it->second.runtimeId;
}

bool ReplayEntityRoster::isKnownPlayer(int64_t uniqueId) const noexcept {
    if (auto const it = mEntities.find(uniqueId); it != mEntities.end()) {
        return it->second.isPlayer;
    }
    for (auto const& [uuid, entry] : mPlayerListByUuid) {
        (void)uuid;
        if (!entry.isRemove && entry.uniqueId == uniqueId) {
            return true;
        }
    }
    return false;
}

std::vector<ports::WorldEntitySnapshot> ReplayEntityRoster::toWorldEntities() const {
    std::vector<TrackedEntity const*> ordered;
    ordered.reserve(mEntities.size());
    for (auto const& [uid, entry] : mEntities) {
        (void)uid;
        ordered.push_back(&entry);
    }

    std::sort(ordered.begin(), ordered.end(), [](TrackedEntity const* a, TrackedEntity const* b) noexcept {
        if (a->isRecordedLocalPlayer != b->isRecordedLocalPlayer) {
            return a->isRecordedLocalPlayer > b->isRecordedLocalPlayer;
        }
        if (a->isPlayer != b->isPlayer) {
            return a->isPlayer > b->isPlayer;
        }
        return a->uniqueId < b->uniqueId;
    });

    std::vector<ports::WorldEntitySnapshot> out;
    out.reserve(ordered.size());
    for (TrackedEntity const* entry : ordered) {
        ports::WorldEntitySnapshot snap;
        if (entry->isRecordedLocalPlayer) {
            snap.choice = "";
            snap.label  = !entry->name.empty() ? entry->name : "Recorder";
        } else if (entry->isPlayer) {
            snap.choice = protocol::isNonZeroUuid(entry->uuid) ? protocol::formatUuidString(entry->uuid)
                                                               : makeEntityChoice(entry->uniqueId);
            snap.label  = !entry->name.empty() ? entry->name : ("Player #" + std::to_string(entry->uniqueId));
        } else {
            snap.choice = makeEntityChoice(entry->uniqueId);
            snap.label  = !entry->actorType.empty() ? entry->actorType : ("Entity #" + std::to_string(entry->uniqueId));
        }
        snap.filter   = entry->isPlayer ? kFilterPlayers : kFilterOther;
        snap.x        = entry->x;
        snap.y        = entry->y;
        snap.z        = entry->z;
        snap.height   = entry->height;
        snap.distance = 0.0f;
        snap.recorder = entry->isRecordedLocalPlayer;
        snap.player   = entry->isPlayer;
        snap.mob      = !entry->isPlayer;
        out.push_back(std::move(snap));
    }
    return out;
}

std::vector<int64_t> ReplayEntityRoster::spawnedEntityUniqueIds() const {
    std::vector<int64_t> ids;
    ids.reserve(mEntities.size());
    for (auto const& [uniqueId, entry] : mEntities) {
        if (entry.spawnPacketId) ids.push_back(uniqueId);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

std::size_t ReplayEntityRoster::size() const noexcept { return mEntities.size(); }

} // namespace playback::core::replay
