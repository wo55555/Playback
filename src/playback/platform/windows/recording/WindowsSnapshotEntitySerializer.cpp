#include "WindowsSnapshotEntitySerializer.h"

#include "WindowsNativeEntitySampler.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/LocalPlayerRemap.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "playback/platform/windows/packet/PlaybackSetEquipmentPacket.h"
#include "playback/ports/PortLogger.h"

#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/shared_types/legacy/LevelEvent.h"
#include "mc/entity/components/UserEntityIdentifierComponent.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/GameRulesChangedPacket.h"
#include "mc/network/packet/LevelEventPacket.h"
#include "mc/network/packet/MobEffectPacket.h"
#include "mc/network/packet/PlayerInputTick.h"
#include "mc/network/packet/PlayerListPacket.h"
#include "mc/network/packet/PlayerListPacketType.h"
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
#include "mc/network/packet/PlayerListPacketPayload.h"
#endif
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
#include "mc/network/packet/ChangeEntityScore.h"
#include "mc/network/packet/ChangeFakePlayerScore.h"
#include "mc/network/packet/ChangePlayerScore.h"
#include "mc/network/packet/RemoveScore.h"
#include "mc/network/packet/SetScorePacketPayload.h"
#else
#include "mc/network/packet/ScorePacketInfo.h"
#endif
#include "mc/network/packet/SetActorLinkPacket.h"
#include "mc/network/packet/SetDisplayObjectivePacket.h"
#include "mc/network/packet/SetScorePacket.h"
#include "mc/network/packet/SetSpawnPositionPacket.h"
#include "mc/network/packet/SetTimePacket.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorLink.h"
#include "mc/world/actor/ActorLinkType.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/effect/MobEffectInstance.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/GameRule.h"
#include "mc/world/level/storage/GameRules.h"
#include "mc/world/level/storage/LevelData.h"
#include "mc/world/scores/DisplayObjective.h"
#include "mc/world/scores/Objective.h"
#include "mc/world/scores/ObjectiveCriteria.h"
#include "mc/world/scores/Scoreboard.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <exception>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

namespace playback::platform::windows::recording {
namespace {

std::unique_ptr<AddPlayerPacket> createSnapshotAddPlayerPacket(Player& player) {
    std::unique_ptr<AddPlayerPacket> packet;
    if (auto nativePacket = player.tryCreateAddActorPacket();
        nativePacket && nativePacket->getId() == MinecraftPacketIds::AddPlayer) {
        packet.reset(static_cast<AddPlayerPacket*>(nativePacket.release()));
    } else {
        packet = std::make_unique<AddPlayerPacket>(player);
    }
    if (*packet->mUuid == mce::UUID{}) {
        if (auto const* userId = player.getEntityContext().tryGetComponent<UserEntityIdentifierComponent>().as_ptr()) {
            packet->mUuid        = *userId->mClientUUID;
            packet->mSenderSubId = userId->mClientSubId;
        }
    }
    return packet;
}

std::optional<uint32_t> serializationMode(auto const& packet) {
    if constexpr (requires { packet.getSerializationMode(); }) {
        return static_cast<uint32_t>(packet.getSerializationMode());
    }
    return std::nullopt;
}

} // namespace

SnapshotEntityCaptureResult
captureWorldSnapshotEntities(LocalPlayer& finalPlayer, ports::LocalPlayerRemapSpec const& remapSpec) {
    SnapshotEntityCaptureResult result;
    auto                        appendEntityPacket = [&](Packet const& packet) {
        BinaryStream stream;
        packet.write(stream);
        result.entityPackets.push_back({static_cast<uint16_t>(packet.getId()), std::move(stream.mBuffer)});
    };

    try {
        auto&      level             = finalPlayer.getLevel();
        auto const dimension         = finalPlayer.getDimensionId();
        auto       snapshotRemapSpec = remapSpec;
        if (!snapshotRemapSpec.sourceUniqueId)
            snapshotRemapSpec.sourceUniqueId = finalPlayer.getOrCreateUniqueID().rawID;
        if (!snapshotRemapSpec.sourceRuntimeId) snapshotRemapSpec.sourceRuntimeId = finalPlayer.getRuntimeID().rawID;
        if (!snapshotRemapSpec.sourceUuid) {
            snapshotRemapSpec.sourceUuid = std::bit_cast<std::array<uint8_t, 16>>(finalPlayer.getUuid());
        }
        if (!snapshotRemapSpec.targetUniqueId)
            snapshotRemapSpec.targetUniqueId = core::protocol::kRecordedPlayerUniqueId;
        if (!snapshotRemapSpec.targetRuntimeId) {
            snapshotRemapSpec.targetRuntimeId = core::protocol::kRecordedPlayerRuntimeId;
        }

        auto timePacket = MinecraftPackets::createPacket(MinecraftPacketIds::SetTime);
        if (!timePacket) {
            result.error = "Unable to create the snapshot time packet";
            return result;
        }
        static_cast<SetTimePacket&>(*timePacket).mTime = level.getTime();
        appendEntityPacket(*timePacket);

        auto const& levelData = level.getLevelData();
        if (auto rulesPacket = MinecraftPackets::createPacket(MinecraftPacketIds::GameRulesChanged)) {
            auto&       rulesOut  = static_cast<GameRulesChangedPacket&>(*rulesPacket);
            auto const& gameRules = level.getGameRules();
            // Always Day / LockTime keep the raw dodaylightcycle rule true even while world time is frozen.
            bool const  daylightLocked = game::compat::isDaylightCycleLocked(levelData);
            bool        anyRule        = false;
            auto const& rules          = *gameRules.mGameRules;
            for (auto const index :
                 {GameRules::GameRulesIndex::DoDaylightCycle, GameRules::GameRulesIndex::DoWeatherCycle}) {
                auto const ruleIndex = static_cast<size_t>(index);
                if (ruleIndex >= rules.size()) continue;
                if (index == GameRules::GameRulesIndex::DoDaylightCycle && daylightLocked) {
                    GameRule lockedRule = rules[ruleIndex];
                    lockedRule.mType    = GameRule::Type::Bool;
                    lockedRule.mValue.get().emplace<bool>(false);
                    rulesOut.mRuleData->mRules->push_back(std::move(lockedRule));
                } else {
                    rulesOut.mRuleData->mRules->push_back(rules[ruleIndex]);
                }
                anyRule = true;
            }
            if (anyRule) appendEntityPacket(*rulesPacket);
        }

        auto spawnPacket = MinecraftPackets::createPacket(MinecraftPacketIds::SetSpawnPosition);
        if (!spawnPacket) {
            result.error = "Unable to create the snapshot spawn position packet";
            return result;
        }
        auto const& spawnPosition = level.getSharedSpawnPos();
        auto&       spawn         = static_cast<SetSpawnPositionPacket&>(*spawnPacket);
        spawn.mPos                = spawnPosition;
        spawn.mSpawnPosType       = SpawnPositionType::WorldSpawn;
        spawn.mDimensionType      = dimension;
        spawn.mSpawnBlockPos      = spawnPosition;
        appendEntityPacket(*spawnPacket);

        float rainLevel      = levelData.mRainLevel;
        float lightningLevel = levelData.mLightningLevel;
        if (auto const& currentDimension = finalPlayer.getDimension();
            currentDimension.mHasWeather && currentDimension.mWeather.get() != nullptr) {
            auto const& weather = *currentDimension.mWeather;
            rainLevel           = weather.mTargetRainLevel;
            lightningLevel      = weather.mTargetLightningLevel;
        }
        auto encodeWeatherLevel = [](float value) {
            return std::clamp(static_cast<int>(std::lround(std::clamp(value, 0.0f, 1.0f) * 65535.0f)), 1, 65535);
        };
        auto appendWeatherEvent = [&appendEntityPacket](SharedTypes::Legacy::LevelEvent event, int data) {
            auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::LevelEvent);
            if (!packet) return false;
            auto& weather    = static_cast<LevelEventPacket&>(*packet);
            weather.mEventId = static_cast<int>(event);
            weather.mPos     = Vec3{};
            weather.mData    = data;
            appendEntityPacket(*packet);
            return true;
        };
        if (!appendWeatherEvent(
                rainLevel > 0.0f ? SharedTypes::Legacy::LevelEvent::StartRaining
                                 : SharedTypes::Legacy::LevelEvent::StopRaining,
                rainLevel > 0.0f ? encodeWeatherLevel(rainLevel) : 0
            )
            || !appendWeatherEvent(
                lightningLevel > 0.0f ? SharedTypes::Legacy::LevelEvent::StartThunderstorm
                                      : SharedTypes::Legacy::LevelEvent::StopThunderstorm,
                lightningLevel > 0.0f ? encodeWeatherLevel(lightningLevel) : 0
            )) {
            result.error = "Unable to create snapshot weather packets";
            return result;
        }

        auto actors = level.getRuntimeActorList();
        // Identity includes the full player list; only living players in this dimension get spawn packets.
        std::vector<Player*>        spawnPlayers;
        std::unordered_set<int64_t> spawnIds;
        std::unordered_set<int64_t> deadIds;
        int                         runtimePlayers = 0;
        auto const                  considerSpawn  = [&](Player& player, bool fromRuntimeList) {
            if (&player == &finalPlayer || player.getDimensionId() != dimension) return;
            auto const uniqueId = player.getOrCreateUniqueID().rawID;
            if (!player.isAlive()) {
                deadIds.insert(uniqueId);
                return;
            }
            if (!spawnIds.insert(uniqueId).second) return;
            spawnPlayers.push_back(&player);
            if (fromRuntimeList) ++runtimePlayers;
        };
        for (auto* actor : actors) {
            if (!actor || !actor->isPlayer()) continue;
            considerSpawn(static_cast<Player&>(*actor), true);
        }
        std::unordered_map<std::string, Player const*> playersByUuid;
        playersByUuid.emplace(finalPlayer.getUuid().asString(), &finalPlayer);
        level.forEachPlayer([&](Player& player) {
            considerSpawn(player, false);
            playersByUuid.emplace(player.getUuid().asString(), &player);
            return true;
        });
        for (auto const* player : spawnPlayers) playersByUuid.emplace(player->getUuid().asString(), player);

        std::vector<PlayerListEntry>            identity;
        std::unordered_map<std::string, size_t> identityIndex;
        auto const                              hasUsableSkin = [](SerializedSkinRef const& skin) {
            if (!skin.mSkinImpl) return false;
            auto const& image = *skin.mSkinImpl->mObject.mSkinImage;
            if (image.mWidth == 0 || image.mHeight == 0 || image.mWidth > 4096 || image.mHeight > 4096) {
                return false;
            }
            auto const expectedBytes = static_cast<size_t>(image.mWidth) * static_cast<size_t>(image.mHeight) * 4u;
            return image.mImageBytes.size() == expectedBytes;
        };
        auto const hasSkin        = [&](PlayerListEntry const& entry) { return hasUsableSkin(*entry.mSkin); };
        auto const upsertIdentity = [&](PlayerListEntry entry) {
            auto const key = entry.mUUID->asString();
            if (key.empty()) return;
            if (!hasSkin(entry)) {
                auto const source = playersByUuid.find(key);
                if (source != playersByUuid.end()) {
                    if (auto const& ownSkin = source->second->mSkin; ownSkin && hasUsableSkin(*ownSkin)) {
                        entry.mSkin->mSkinImpl = ownSkin->mSkinImpl;
                    }
                }
            }
            auto const [found, inserted] = identityIndex.emplace(key, identity.size());
            if (inserted) {
                identity.push_back(std::move(entry));
                return;
            }
            auto& existing = identity[found->second];
            // PlayerListEntry's move assignment is not exported in newer SDKs.
            if (!hasSkin(existing) && hasSkin(entry)) {
                std::destroy_at(&existing);
                std::construct_at(&existing, std::move(entry));
            }
        };
        for (auto const& listed : level.getPlayerList()) upsertIdentity(PlayerListEntry(listed.second));
        upsertIdentity(PlayerListEntry(finalPlayer));
        for (auto const* player : spawnPlayers) upsertIdentity(PlayerListEntry(*player));

        auto appendRemappedEntityPacket = [&](Packet const& packet) -> bool {
            BinaryStream stream;
            packet.write(stream);
            auto const packetId = static_cast<uint16_t>(packet.getId());
            auto       remap =
                ports::packetCodec()
                    .remapLocalPlayerPacket(packetId, stream.mBuffer, snapshotRemapSpec, serializationMode(packet));
            switch (remap.status) {
            case ports::LocalPlayerRemapStatus::Remapped:
                result.entityPackets.push_back({packetId, std::move(remap.payload)});
                return true;
            case ports::LocalPlayerRemapStatus::NotApplicable:
            case ports::LocalPlayerRemapStatus::NotMatched:
                result.entityPackets.push_back({packetId, std::move(stream.mBuffer)});
                return true;
            case ports::LocalPlayerRemapStatus::SourceUnresolved:
            case ports::LocalPlayerRemapStatus::Failed:
            case ports::LocalPlayerRemapStatus::Unsupported: {
                ports::portLogger()
                    .warn("Unable to remap snapshot entity packet {} (id={})", packet.getName(), packetId);
                auto const* descriptor = core::recording::findLocalPlayerRemapDescriptor(packetId);
                if (descriptor && descriptor->scrubsPrivacyStrings) {
                    result.error = "Unable to remap privacy-sensitive snapshot packet";
                    return false;
                }
                return true;
            }
            }
            result.error = "Unexpected local player remap status for snapshot packet";
            return false;
        };

        if (!identity.empty()) {
            auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::PlayerList);
            if (!packet) {
                result.error = "Unable to create the entity snapshot player list packet";
                return result;
            }
            auto& playerListPacket = static_cast<PlayerListPacket&>(*packet);
            [](auto& pkt) {
                if constexpr (requires { pkt.mAction; }) {
                    pkt.mAction = PlayerListPacketType::Add;
                }
            }(playerListPacket);
            playerListPacket.mEntries->reserve(identity.size());
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
            for (auto const& entry : identity) {
                playerListPacket.mEntries->emplace_back(PlayerListPacketPayload::AddEntry(entry));
            }
#else
            for (auto& entry : identity) playerListPacket.mEntries->emplace_back(std::move(entry));
#endif
            if (!appendRemappedEntityPacket(playerListPacket)) return result;
        }

        auto appendActorState = [&](Actor const& actor, ActorRuntimeID runtimeId) {
            for (auto const& effect : actor.getAllEffects()) {
                auto effectPacket = MinecraftPackets::createPacket(MinecraftPacketIds::MobEffect);
                if (!effectPacket) {
                    result.error = "Unable to create an entity snapshot effect packet";
                    return false;
                }
                auto& payload                = static_cast<MobEffectPacket&>(*effectPacket);
                payload.mRuntimeId           = runtimeId;
                payload.mEffectDurationTicks = *effect.mDuration;
                payload.mEventId             = MobEffectPacketPayload::Event::Add;
                payload.mEffectId            = static_cast<int>(effect.mId);
                payload.mEffectAmplifier     = effect.mAmplifier;
                payload.mShowParticles       = effect.mEffectVisible;
                payload.mAmbient             = effect.mAmbient;
                payload.mTick->mValue        = 0;
                appendEntityPacket(*effectPacket);
            }
            if (actor.isPlayer() || actor.hasCategory(ActorCategory::Mob)) {
                auto const selectedSlot =
                    actor.isPlayer() ? static_cast<Player const&>(actor).getSelectedItemSlot() : 0;
                packet::PlaybackSetEquipmentPacket equipment(actor, runtimeId, selectedSlot);
                for (auto const& packet : equipment.createPackets()) appendEntityPacket(*packet);
            }
            return true;
        };

        // The local player is required even when missing from the transient runtime actor list.
        auto recordedPlayer             = createSnapshotAddPlayerPacket(finalPlayer);
        recordedPlayer->mPlayerGameType = finalPlayer.getPlayerGameType();
        BinaryStream recordedPlayerStream;
        recordedPlayer->write(recordedPlayerStream);
        auto localPlayerRemap = ports::packetCodec().remapLocalPlayerPacket(
            core::protocol::PacketIds::AddPlayer,
            recordedPlayerStream.mBuffer,
            snapshotRemapSpec,
            serializationMode(*recordedPlayer)
        );
        if (!localPlayerRemap.remapped() || localPlayerRemap.payload.empty()) {
            result.error = "Unable to remap recorded local player snapshot packet";
            return result;
        }
        result.localPlayerPayload = std::move(localPlayerRemap.payload);
        if (!appendActorState(finalPlayer, ActorRuntimeID{snapshotRemapSpec.targetRuntimeId})) return result;

        std::unordered_set<int64_t> serializedActorIds;
        std::vector<Actor const*>   ridingActors;
        serializedActorIds.insert(finalPlayer.getOrCreateUniqueID().rawID);
        if (game::compat::isActorRiding(finalPlayer)) ridingActors.push_back(&finalPlayer);
        auto appendSpawn = [&](Packet& packet, Actor& actor) {
            syncAddActorPacketTransform(packet, actor);
            serializedActorIds.insert(actor.getOrCreateUniqueID().rawID);
            if (game::compat::isActorRiding(actor)) ridingActors.push_back(&actor);
            return appendRemappedEntityPacket(packet) && appendActorState(actor, actor.getRuntimeID());
        };
        for (auto* actor : actors) {
            if (!actor || actor->isPlayer() || !actor->isAlive() || actor->getDimensionId() != dimension) continue;
            auto packet = actor->tryCreateAddActorPacket();
            if (packet && !appendSpawn(*packet, *actor)) return result;
        }
        for (auto* player : spawnPlayers) {
            auto packet = createSnapshotAddPlayerPacket(*player);
            if (!appendSpawn(*packet, *player)) return result;
        }
        for (auto const* rider : ridingActors) {
            auto const* vehicle = rider->getVehicle();
            if (!vehicle || !vehicle->isAlive() || vehicle->getDimensionId() != dimension) continue;
            if (!serializedActorIds.contains(vehicle->getOrCreateUniqueID().rawID)) continue;

            auto linkPacket = MinecraftPackets::createPacket(MinecraftPacketIds::SetActorLink);
            if (!linkPacket) {
                result.error = "Unable to create a snapshot actor link packet";
                return result;
            }
            auto& link                   = *static_cast<SetActorLinkPacket&>(*linkPacket).mLink;
            link.type                    = ActorLinkType::Riding;
            link.A                       = vehicle->getOrCreateUniqueID();
            link.B                       = rider->getOrCreateUniqueID();
            link.mImmediate              = true;
            link.mPassengerInitiated     = false;
            link.mVehicleAngularVelocity = 0.0f;
            if (!appendRemappedEntityPacket(*linkPacket)) return result;
        }
        ports::portLogger().debug(
            "replay snapshot players runtime={} listed={} serialized={} deadSkipped={} identity={}",
            runtimePlayers,
            static_cast<int>(spawnPlayers.size()),
            static_cast<int>(spawnIds.size()),
            static_cast<int>(deadIds.size()),
            static_cast<int>(identity.size())
        );

        auto&                                scoreboard = level.getScoreboard();
        std::unordered_set<Objective const*> displayedObjectives;
        for (auto const& slot : scoreboard.getDisplayObjectiveSlotNames()) {
            auto const* display = scoreboard.getDisplayObjective(slot);
            if (!display || !display->mObjective) continue;

            auto const& objective = *display->mObjective;
            auto        packet    = MinecraftPackets::createPacket(MinecraftPacketIds::SetDisplayObjective);
            if (!packet) {
                result.error = "Unable to create a snapshot display objective packet";
                return result;
            }
            auto& payload                 = static_cast<SetDisplayObjectivePacket&>(*packet);
            payload.mDisplaySlotName      = slot;
            payload.mObjectiveName        = *objective.mName;
            payload.mObjectiveDisplayName = *objective.mDisplayName;
            payload.mCriteriaName         = objective.mCriteria.mName;
            payload.mSortOrder            = display->mSortOrder;
            appendEntityPacket(*packet);
            displayedObjectives.emplace(&objective);
        }

        for (auto const* objective : displayedObjectives) {
            for (auto const& [scoreboardId, score] : *objective->mScores) {
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
                SetScorePacket packet(SetScorePacketPayload::change(scoreboardId, *objective));
                for (auto& info : *packet.mScoreInfo) {
                    std::visit(
                        [&](auto& entry) {
                            using Entry = std::decay_t<decltype(entry)>;
                            if constexpr (!std::is_same_v<Entry, RemoveScore>) {
                                entry.mScoreValue = score;
                            }
                        },
                        info
                    );
                }
#else
                SetScorePacket packet(ScorePacketType::Change, scoreboardId, *objective);
                for (auto& info : *packet.mScoreInfo) info.mScoreValue = score;
#endif
                if (!appendRemappedEntityPacket(packet)) return result;
            }
        }
        result.ok = true;
    } catch (std::exception const& exception) {
        result.error = "Unable to serialize the entity snapshot: " + std::string(exception.what());
    } catch (...) {
        result.error = "Unable to serialize the entity snapshot";
    }
    return result;
}

} // namespace playback::platform::windows::recording
