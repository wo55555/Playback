#if defined(_WIN32)

#include "playback/game/Client.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/recording/LocalPlayerRemap.h"

#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/ActorEventPacket.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/AnimatePacket.h"
#include "mc/network/packet/BossEventPacket.h"
#include "mc/network/packet/LevelSoundEventPacket.h"
#include "mc/network/packet/MobArmorEquipmentPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/PlayerListPacket.h"
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
#include "mc/network/packet/PlayerListPacketPayload.h"
#endif
#include "mc/network/packet/PlayerListPacketType.h"
#include "mc/network/packet/PlayerLocationPacket.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/network/packet/PlayerUpdateEntityOverridesPacket.h"
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
#include "mc/network/packet/SetScorePacketPayload.h"
#else
#include "mc/network/packet/ScorePacketInfo.h"
#endif
#include "mc/network/packet/ScoreboardIdentityPacketInfo.h"
#include "mc/network/packet/SetScorePacket.h"
#include "mc/network/packet/SetScoreboardIdentityPacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/world/actor/ActorLink.h"
#include "mc/world/actor/player/PlayerListEntry.h"

#include <array>
#include <bit>
#include <utility>
#include <variant>

namespace playback::platform::windows::mc::detail {
namespace {

namespace ids = core::protocol::PacketIds;
namespace recording = core::recording;
using Spec      = core::protocol::LocalPlayerRemapSpec;
using Status    = core::protocol::LocalPlayerRemapStatus;
using UuidBytes = std::array<uint8_t, 16>;

bool remapUnique(ActorUniqueID& id, Spec const& spec) {
    return recording::remapUniqueIdIfMatches(id.rawID, spec);
}

bool remapRuntime(ActorRuntimeID& id, Spec const& spec) {
    return recording::remapRuntimeIdIfMatches(id.rawID, spec);
}

bool remapUuid(mce::UUID& uuid, Spec const& spec) {
    auto bytes = std::bit_cast<UuidBytes>(uuid);
    if (!recording::remapUuidIfMatches(bytes, spec)) return false;
    uuid = std::bit_cast<mce::UUID>(bytes);
    return true;
}

template <class T>
bool remapLinks(T& pkt, Spec const& spec) {
    bool matched = false;
    for (auto& link : *pkt.mLinks) {
        matched |= remapUnique(link.A, spec);
        matched |= remapUnique(link.B, spec);
    }
    return matched;
}

template <class T>
bool remapAddPlayer(T& pkt, Spec const& spec) {
    bool const linksMatched = remapLinks(pkt, spec);
    auto&      uniqueId     = [&]() -> ActorUniqueID& {
        if constexpr (requires { pkt.mEntityId; }) return *pkt.mEntityId;
        else return *pkt.mAbilitiesData->mTargetPlayer;
    }();
    auto const uuid = std::bit_cast<UuidBytes>(*pkt.mUuid);
    if (!recording::matchesLocalPlayerIdentity(uniqueId.rawID, pkt.mRuntimeId->rawID, uuid, spec)) return linksMatched;
    uniqueId.rawID        = spec.targetUniqueId;
    pkt.mRuntimeId->rawID = spec.targetRuntimeId;
    pkt.mUuid             = std::bit_cast<mce::UUID>(spec.targetUuid);
    recording::scrubPrivacyString(*pkt.mPlatformOnlineId);
    recording::scrubPrivacyString(*pkt.mDeviceId);
    return true;
}

template <class T>
Status remapPlayerList(T& pkt, Spec const& spec) {
    bool matched = false;
    auto add = [&](auto& item) {
        auto const uuid = std::bit_cast<UuidBytes>(*item.mUUID);
        if (!recording::matchesLocalPlayerIdentity(item.mId->rawID, std::nullopt, uuid, spec)) return;
        item.mId->rawID = spec.targetUniqueId;
        item.mUUID      = std::bit_cast<mce::UUID>(spec.targetUuid);
        recording::scrubPrivacyString(*item.mXUID);
        recording::scrubPrivacyString(*item.mPlatformOnlineId);
        matched = true;
    };
    bool sawRemove = false;
    auto remove = [&](auto& item) {
        sawRemove = true;
        matched |= remapUuid(*item.mUUID, spec);
    };
    // Before 26.40 the action applies to the entire list.
    if constexpr (requires { pkt.mAction; }) {
        if (pkt.mAction != PlayerListPacketType::Add && pkt.mAction != PlayerListPacketType::Remove) {
            return Status::Failed;
        }
        for (auto& entry : *pkt.mEntries) {
            if (pkt.mAction == PlayerListPacketType::Add) add(entry);
            else remove(entry);
        }
    } else {
        for (auto& entry : *pkt.mEntries) {
            if (entry.valueless_by_exception()) return Status::Failed;
            std::visit(
                [&](auto& item) {
                    if constexpr (requires { item.mId; }) add(item);
                    else remove(item);
                },
                entry
            );
        }
    }
    if (sawRemove && !spec.sourceUuid) return Status::SourceUnresolved;
    return matched ? Status::Remapped : Status::NotMatched;
}

bool remapScores(SetScorePacket& pkt, Spec const& spec) {
    bool matched = false;
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
    for (auto& info : *pkt.mScoreInfo) {
        if (auto* player = std::get_if<ChangePlayerScore>(&info)) {
            matched |= recording::remapUniqueIdIfMatches(player->mPlayerId->mActorUniqueId, spec);
        } else if (auto* entity = std::get_if<ChangeEntityScore>(&info)) {
            matched |= remapUnique(entity->mEntityId, spec);
        }
    }
#else
    if (pkt.mType != ScorePacketType::Change) return false;
    for (auto& info : *pkt.mScoreInfo) {
        if (info.mIdentityType == IdentityDefinition::Type::Player) {
            matched |= recording::remapUniqueIdIfMatches(info.mPlayerId->mActorUniqueId, spec);
        } else if (info.mIdentityType == IdentityDefinition::Type::Entity) {
            matched |= remapUnique(info.mEntityId, spec);
        }
    }
#endif
    return matched;
}

template <class T>
bool remapScoreboardIdentity(T& pkt, Spec const& spec) {
    if (pkt.mType != ScoreboardIdentityPacketType::Update) return false;
    bool matched = false;
    for (auto& entry : *pkt.mIdentityInfo) {
        if constexpr (requires { entry.mPlayerId->mActorUniqueId; }) {
            matched |= recording::remapUniqueIdIfMatches(entry.mPlayerId->mActorUniqueId, spec);
        } else {
            auto& playerId = *entry.mPlayerId;
            if (playerId) matched |= recording::remapUniqueIdIfMatches(*playerId, spec);
        }
    }
    return matched;
}

Status remapFields(::Packet& packet, uint16_t packetId, Spec const& spec) {
    bool matched = false;
    switch (packetId) {
    case ids::StartGame: {
        auto& pkt = static_cast<StartGamePacket&>(packet);
        matched  = remapUnique(pkt.mEntityId, spec);
        matched |= remapRuntime(pkt.mRuntimeId, spec);
        break;
    }
    case ids::AddPlayer: matched = remapAddPlayer(static_cast<AddPlayerPacket&>(packet), spec); break;
    case ids::AddActor: matched = remapLinks(static_cast<AddActorPacket&>(packet), spec); break;
    case ids::ActorEvent: matched = remapRuntime(static_cast<ActorEventPacket&>(packet).mRuntimeId, spec); break;
    case ids::PlayerEquipment: matched = remapRuntime(static_cast<MobEquipmentPacket&>(packet).mRuntimeId, spec); break;
    case ids::MobArmorEquipment:
        matched = remapRuntime(static_cast<MobArmorEquipmentPacket&>(packet).mRuntimeId, spec);
        break;
    case ids::Animate: matched = remapRuntime(static_cast<AnimatePacket&>(packet).mRuntimeId, spec); break;
    case ids::PlayerList: return remapPlayerList(static_cast<PlayerListPacket&>(packet), spec);
    case ids::BossEvent: matched = remapUnique(static_cast<BossEventPacket&>(packet).mBossID, spec); break;
    case ids::PlayerSkin: matched = remapUuid(*static_cast<PlayerSkinPacket&>(packet).mUUID, spec); break;
    case ids::SetScore: matched = remapScores(static_cast<SetScorePacket&>(packet), spec); break;
    case ids::SetScoreboardIdentity:
        matched = remapScoreboardIdentity(static_cast<SetScoreboardIdentityPacket&>(packet), spec);
        break;
    case ids::LevelSoundEvent: matched = remapUnique(static_cast<LevelSoundEventPacket&>(packet).mActor, spec); break;
    case ids::PlayerUpdateEntityOverridesPacket:
        matched = remapUnique(static_cast<PlayerUpdateEntityOverridesPacket&>(packet).mId, spec);
        break;
    case ids::PlayerLocation: matched = remapUnique(static_cast<PlayerLocationPacket&>(packet).mId, spec); break;
    default: return Status::Failed;
    }
    return matched ? Status::Remapped : Status::NotMatched;
}

} // namespace

game::LocalPlayerRemapResult remapNativeLocalPlayerPacket(
    game::Context&,
    uint16_t                          packetId,
    std::string_view                  payload,
    game::LocalPlayerRemapSpec const& gameSpec,
    std::optional<uint32_t>           serializationMode
) {
    auto toGameStatus = [](Status s) {
        switch (s) {
        case Status::NotApplicable: return game::LocalPlayerRemapStatus::NotApplicable;
        case Status::SourceUnresolved: return game::LocalPlayerRemapStatus::SourceUnresolved;
        case Status::NotMatched: return game::LocalPlayerRemapStatus::NotMatched;
        case Status::Remapped: return game::LocalPlayerRemapStatus::Remapped;
        case Status::Unsupported: return game::LocalPlayerRemapStatus::Unsupported;
        case Status::Failed: return game::LocalPlayerRemapStatus::Failed;
        }
        return game::LocalPlayerRemapStatus::Failed;
    };
    Spec const spec{
        gameSpec.sourceUniqueId,
        gameSpec.sourceRuntimeId,
        gameSpec.sourceUuid,
        gameSpec.targetUniqueId,
        gameSpec.targetRuntimeId,
        gameSpec.targetUuid,
    };
    if (!recording::isNativeLocalPlayerRemapPacket(packetId))
        return {game::LocalPlayerRemapStatus::Unsupported, {}};
    if (!core::protocol::isSupportedSerializationMode(serializationMode)) {
        return {game::LocalPlayerRemapStatus::Unsupported, {}};
    }
    if (payload.empty()) return {game::LocalPlayerRemapStatus::Failed, {}};
    auto const precondition = recording::classifyLocalPlayerRemapPrecondition(packetId, spec);
    if (precondition != Status::NotMatched) return {toGameStatus(precondition), {}};

    try {
        auto const id = static_cast<MinecraftPacketIds>(packetId);
        auto packet   = MinecraftPackets::createPacket(id);
        if (!packet || packet->getId() != id) return {game::LocalPlayerRemapStatus::Failed, {}};

        // Use Packet directly: reflection overloads hide read(stream) on some derived packets.
        ReadOnlyBinaryStream input(payload, false);
        if (!packet->read(input) || !input.ensureReadCompleted()) return {game::LocalPlayerRemapStatus::Failed, {}};
        auto const status = remapFields(*packet, packetId, spec);
        if (status != Status::Remapped) return {toGameStatus(status), {}};

        BinaryStream output;
        packet->write(output);
        if (output.mBuffer.empty()) return {game::LocalPlayerRemapStatus::Failed, {}};
        return {game::LocalPlayerRemapStatus::Remapped, std::move(output.mBuffer)};
    } catch (...) {
        return {game::LocalPlayerRemapStatus::Failed, {}};
    }
}

} // namespace playback::platform::windows::mc::detail

#endif
