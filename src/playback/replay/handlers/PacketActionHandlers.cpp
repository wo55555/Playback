#include "ReplayActionHandlers.h"

#include "playback/packet/PacketLifecycle.h"
#include "playback/replay/ReplaySessionInternal.h"

#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/shared_types/legacy/LevelEvent.h"
#include "mc/network/MinecraftPacketIds.h"

#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace playback::replay {
using namespace playback::packet;
using namespace detail;

class ReplaySessionActionAccess::CreateLocalPlayerActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::CreateLocalPlayer; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        auto const       remaining = data.getWritePointer() - data.mReadPointer;
        std::string_view payload(data.view().data() + data.mReadPointer, remaining);
        data.mReadPointer += remaining;

        if (session.mIsProcessingSnapshot) {
            if (session.mPendingSnapshotLocalPlayer) {
                if (session.isCrossVersionMode()) {
                    getLogger().warn(
                        "Replay snapshot {} contains duplicate CreateLocalPlayer action",
                        session.mReaderIndex
                    );
                    session.recordDroppedFrames();
                    return;
                }
                getLogger().error(
                    "Replay snapshot {} contains more than one CreateLocalPlayer action",
                    session.mReaderIndex
                );
                session.mReplayFailed = true;
                return;
            }
            session.mPendingSnapshotLocalPlayer = std::string(payload);
            return;
        }

        if (!session.applyGamePacket(MinecraftPacketIds::AddPlayer, payload, true)) {
            if (session.isCrossVersionMode()) session.recordDroppedPacket();
            else session.mReplayFailed = true;
        }
    }
};

class ReplaySessionActionAccess::ConfigurationPacketActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::ConfigurationPacket; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        if (!session.mIsProcessingSnapshot) {
            throw std::runtime_error("Configuration packet appeared outside a replay snapshot");
        }

        auto const       packetIdValue = data.getVarInt().value();
        auto const       packetId      = static_cast<MinecraftPacketIds>(packetIdValue);
        auto const       remaining     = data.getWritePointer() - data.mReadPointer;
        std::string_view payload(data.view().data() + data.mReadPointer, remaining);
        data.mReadPointer += remaining;

        if (session.mSkipCurrentSnapshotConfigPackets) {
            return;
        }

        // A newer recorder may classify as configuration a packet this build still treats as timeline; skip it.
        auto const semantics = describePacketLifecycle(packetId);
        if (!semantics.isConfiguration()) {
            if (session.mUnknownConfigurationPackets.insert(packetIdValue).second) {
                getLogger().warn(
                    "Skipping configuration packet {} recorded with an unknown lifecycle ({} in this build)",
                    packetIdValue,
                    packetLifecycleName(semantics.lifecycle)
                );
            }
            return;
        }

        auto const applied = session.mAppliedConfigurationPackets.find(packetIdValue);
        if (!semantics.shouldReplayEverySnapshot() && applied != session.mAppliedConfigurationPackets.end()
            && applied->second == payload) {
            return;
        }

        if (semantics.lifecycle == PacketLifecycle::PreWorldHandshake) {
            session.mAppliedConfigurationPackets.insert_or_assign(packetIdValue, std::string(payload));
            return;
        }

        if (!session.applyGamePacket(packetId, payload)) {
            if (session.isCrossVersionMode()) {
                getLogger().warn("Dropping incompatible replay configuration packet {}", packetIdValue);
                session.recordDroppedPacket();
                return;
            }
            getLogger().error("Unable to apply replay configuration packet {}", packetIdValue);
            session.mReplayFailed = true;
            return;
        }
        session.mAppliedConfigurationPackets.insert_or_assign(packetIdValue, std::string(payload));
    }
};

class ReplaySessionActionAccess::GamePacketActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::GamePacket; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        auto const       packetId  = static_cast<MinecraftPacketIds>(data.getVarInt().value());
        auto const       remaining = data.getWritePointer() - data.mReadPointer;
        std::string_view payload(data.view().data() + data.mReadPointer, remaining);
        data.mReadPointer += remaining;

        if (packetId == MinecraftPacketIds::FullChunkData || packetId == MinecraftPacketIds::SubChunkPacket) {
            if (session.isCrossVersionMode() && session.mUsingPersistentChunks) return;
            int const index = session.cacheInlineChunkPacket(packetId, std::string(payload));
            session.enqueueCachedChunkPacket(index, packetId == MinecraftPacketIds::FullChunkData);
            return;
        }

        if (session.mIsProcessingSnapshot) {
            bool applyImmediately = packetId == MinecraftPacketIds::DimensionDataPacket
                                 || packetId == MinecraftPacketIds::SetTime
                                 || packetId == MinecraftPacketIds::GameRulesChanged;
            if (!applyImmediately && packetId == MinecraftPacketIds::LevelEvent) {
                ReadOnlyBinaryStream peek(payload, false);
                if (auto const eventId = peek.getVarInt()) {
                    auto const event = static_cast<SharedTypes::Legacy::LevelEvent>(*eventId);
                    applyImmediately = event == SharedTypes::Legacy::LevelEvent::StartRaining
                                    || event == SharedTypes::Legacy::LevelEvent::StopRaining
                                    || event == SharedTypes::Legacy::LevelEvent::StartThunderstorm
                                    || event == SharedTypes::Legacy::LevelEvent::StopThunderstorm;
                }
            }
            if (applyImmediately) {
                if (!session.applyGamePacket(packetId, payload)) {
                    if (session.isCrossVersionMode()) session.recordDroppedPacket();
                    else session.mReplayFailed = true;
                }
                return;
            }
            session.mPendingSnapshotGamePackets.emplace_back(packetId, std::string(payload));
            return;
        }
        if (!session.applyGamePacket(packetId, payload)) {
            if (session.isCrossVersionMode()) session.recordDroppedPacket();
            else session.mReplayFailed = true;
        }
    }
};

void registerPacketActionHandlers(action::ActionHandlerRegistry& registry) {
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::CreateLocalPlayerActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::ConfigurationPacketActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::GamePacketActionHandler>());
}

} // namespace playback::replay
