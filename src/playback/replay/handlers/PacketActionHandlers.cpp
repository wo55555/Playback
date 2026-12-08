#include "playback/replay/ReplaySession.h"

#include "playback/packet/PacketLifecycle.h"
#include "playback/replay/ReplaySessionInternal.h"

#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/shared_types/legacy/LevelEvent.h"
#include "mc/network/MinecraftPacketIds.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace playback::replay {
using namespace playback::packet;
using namespace detail;

void ReplaySession::onCreateLocalPlayer(std::string_view rawAddPlayerPayload) {
    if (mIsProcessingSnapshot) {
        if (mPendingSnapshotLocalPlayer) {
            if (isCrossVersionMode()) {
                getLogger().warn("Replay snapshot {} contains duplicate CreateLocalPlayer action", mReaderIndex);
                recordDroppedFrames();
                return;
            }
            getLogger().error("Replay snapshot {} contains more than one CreateLocalPlayer action", mReaderIndex);
            mReplayFailed = true;
            return;
        }
        mPendingSnapshotLocalPlayer = std::string(rawAddPlayerPayload);
        return;
    }

    if (!applyGamePacket(MinecraftPacketIds::AddPlayer, rawAddPlayerPayload, true)) {
        if (isCrossVersionMode()) recordDroppedPacket();
        else mReplayFailed = true;
    }
}

void ReplaySession::onConfigurationPacket(uint16_t packetId, std::string_view payload) {
    if (!mIsProcessingSnapshot) {
        failAction("Configuration packet appeared outside a replay snapshot");
        return;
    }

    auto const mcPacketId = static_cast<MinecraftPacketIds>(packetId);
    auto const semantics  = describePacketLifecycle(mcPacketId);
    switch (mConfigPacketFilter.evaluate(packetId, payload)) {
    case core::replay::ConfigPacketDecision::SkipSnapshotSuppressed:
    case core::replay::ConfigPacketDecision::SkipDuplicate:
        return;
    case core::replay::ConfigPacketDecision::SkipNonConfig:
        // A newer recorder may classify as configuration a packet this build still treats as timeline; skip it.
        if (mConfigPacketFilter.markUnknownSeen(packetId)) {
            getLogger().warn(
                "Skipping configuration packet {} recorded with an unknown lifecycle ({} in this build)",
                packetId,
                packetLifecycleName(semantics.lifecycle)
            );
        }
        return;
    case core::replay::ConfigPacketDecision::Apply:
        break;
    }

    if (semantics.lifecycle == PacketLifecycle::PreWorldHandshake) {
        mConfigPacketFilter.recordApplied(packetId, payload);
        return;
    }

    if (!applyGamePacket(mcPacketId, payload)) {
        if (isCrossVersionMode()) {
            getLogger().warn("Dropping incompatible replay configuration packet {}", packetId);
            recordDroppedPacket();
            return;
        }
        getLogger().error("Unable to apply replay configuration packet {}", packetId);
        mReplayFailed = true;
        return;
    }
    mConfigPacketFilter.recordApplied(packetId, payload);
}

void ReplaySession::onGamePacket(uint16_t packetId, std::string_view payload) {
    auto const mcPacketId = static_cast<MinecraftPacketIds>(packetId);

    if (mcPacketId == MinecraftPacketIds::FullChunkData || mcPacketId == MinecraftPacketIds::SubChunkPacket) {
        if (isCrossVersionMode() && mUsingPersistentChunks) return;
        int const index = cacheInlineChunkPacket(mcPacketId, std::string(payload));
        enqueueCachedChunkPacket(index, mcPacketId == MinecraftPacketIds::FullChunkData);
        return;
    }

    if (mIsProcessingSnapshot) {
        bool applyImmediately = mcPacketId == MinecraftPacketIds::DimensionDataPacket
                             || mcPacketId == MinecraftPacketIds::SetTime
                             || mcPacketId == MinecraftPacketIds::GameRulesChanged;
        if (!applyImmediately && mcPacketId == MinecraftPacketIds::LevelEvent) {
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
            if (!applyGamePacket(mcPacketId, payload)) {
                if (isCrossVersionMode()) recordDroppedPacket();
                else mReplayFailed = true;
            }
            return;
        }
        mPendingSnapshotGamePackets.emplace_back(mcPacketId, std::string(payload));
        return;
    }
    if (!applyGamePacket(mcPacketId, payload)) {
        if (isCrossVersionMode()) recordDroppedPacket();
        else mReplayFailed = true;
    }
}

} // namespace playback::replay
