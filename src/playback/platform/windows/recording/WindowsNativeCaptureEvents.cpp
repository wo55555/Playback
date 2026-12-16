#include "WindowsNativeCaptureEvents.h"

#include "WindowsNativeEntitySampler.h"
#include "WindowsNativeSnapshotState.h"
#include "WindowsNativeTerrainCapture.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/DimensionCompat.h"
#include "playback/platform/windows/packet/PlaybackSetEquipmentPacket.h"
#include "playback/platform/windows/runtime/WindowsGameRuntime.h"
#include "playback/ports/PlatformHost.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddItemActorPacket.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/UpdateBlockPacket.h"
#include "mc/network/packet/UpdateBlockSyncedPacket.h"
#include "mc/network/packet/UpdateSubChunkBlocksPacket.h"
#include "mc/network/packet/UpdateSubChunkNetworkBlockInfo.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"

#include <exception>
#include <utility>

namespace playback::platform::windows::recording {
namespace {

template <class PacketType>
std::optional<uint32_t> extractSerializationMode(PacketType const& packet) {
    if constexpr (requires { packet.getSerializationMode(); }) {
        return static_cast<uint32_t>(packet.getSerializationMode());
    }
    return std::nullopt;
}

bool hasNullEntityData(Packet const& packet) {
    auto missing = [](auto const& spawn) {
        if constexpr (requires { spawn.mEntityData; }) return spawn.mEntityData == nullptr;
        return false;
    };
    switch (packet.getId()) {
    case MinecraftPacketIds::AddActor:
        return missing(static_cast<AddActorPacket const&>(packet));
    case MinecraftPacketIds::AddItemActor:
        return missing(static_cast<AddItemActorPacket const&>(packet));
    default:
        return false;
    }
}

bool portableBlockNetworkId(uint& runtimeId, BlockPalette const& palette) {
    auto const& blocks = *palette.mBlockFromNetworkId;
    if (runtimeId >= blocks.size()) return false;
    auto const* block = blocks[runtimeId];
    if (!block || block->mSerializationIdHashForNetwork == 0 || runtimeId == block->mSerializationIdHashForNetwork) {
        return false;
    }
    runtimeId = block->mSerializationIdHashForNetwork;
    return true;
}

bool makeBlockNetworkIdsPortable(Packet& packet, BlockPalette const& palette) {
    switch (packet.getId()) {
    case MinecraftPacketIds::UpdateBlock:
        return portableBlockNetworkId(static_cast<UpdateBlockPacket&>(packet).mRuntimeId, palette);
    case MinecraftPacketIds::UpdateBlockSynced:
        return portableBlockNetworkId(static_cast<UpdateBlockSyncedPacket&>(packet).mRuntimeId, palette);
    case MinecraftPacketIds::UpdateSubChunkBlocks: {
        auto& changed = *static_cast<UpdateSubChunkBlocksPacket&>(packet).mBlocksChanged;
        bool  updated = false;
        for (auto* blocks : {&*changed.mStandards, &*changed.mExtras}) {
            for (auto& info : *blocks) updated |= portableBlockNetworkId(info.mRuntimeId, palette);
        }
        return updated;
    }
    default:
        return false;
    }
}

std::string serialize(Packet const& packet) {
    BinaryStream stream;
    packet.write(stream);
    return std::move(stream.mBuffer);
}

// Configuration and player metadata can arrive before a recording starts.
bool isPassivePacket(uint16_t id) {
    using namespace core::protocol;
    return packet::describePacketLifecycle(id).isConfiguration() || id == PacketIds::SetTime
        || id == PacketIds::PlayerList || id == PacketIds::PlayerSkin || id == PacketIds::ChangeDimension;
}

} // namespace

WindowsNativeCaptureEvents& WindowsNativeCaptureEvents::instance() noexcept {
    static WindowsNativeCaptureEvents events;
    return events;
}

void WindowsNativeCaptureEvents::setRuntime(WindowsGameRuntime* runtime) noexcept { mRuntime.store(runtime); }

void WindowsNativeCaptureEvents::setTerrainCapture(WindowsNativeTerrainCapture* terrain) noexcept {
    mTerrainCapture.store(terrain);
}

void WindowsNativeCaptureEvents::setSnapshotState(WindowsNativeSnapshotState* snapshotState) noexcept {
    mSnapshotState.store(snapshotState);
}

void WindowsNativeCaptureEvents::setLocalViewFrameSink(LocalViewFrameSink sink) {
    std::lock_guard lock(mSinkMutex);
    mLocalViewFrameSink.swap(sink);
}

void WindowsNativeCaptureEvents::setSynthesizedPacketSink(SynthesizedPacketSink sink) {
    std::lock_guard lock(mSinkMutex);
    mSynthesizedPacketSink.swap(sink);
}

void WindowsNativeCaptureEvents::setDimensionTransitionSink(DimensionTransitionSink sink) {
    std::lock_guard lock(mSinkMutex);
    mDimensionTransitionSink.swap(sink);
}

void WindowsNativeCaptureEvents::setMemorySoundSink(MemorySoundSink sink) {
    std::lock_guard lock(mSinkMutex);
    mMemorySoundSink.swap(sink);
}

void WindowsNativeCaptureEvents::setCaptureActive(bool active, bool paused) {
    mState.store(!active ? State::Inactive : paused ? State::Paused : State::Active);
}

bool WindowsNativeCaptureEvents::isCaptureActive() const noexcept { return mState.load() != State::Inactive; }
bool WindowsNativeCaptureEvents::isCapturePaused() const noexcept { return mState.load() == State::Paused; }

void WindowsNativeCaptureEvents::emitLocalViewFrame(float alpha) {
    if (auto sink = copySink(mLocalViewFrameSink)) sink(alpha);
}

void WindowsNativeCaptureEvents::emitSynthesizedPacket(
    uint16_t                packetId,
    std::string             payload,
    std::optional<uint32_t> serializationMode
) {
    if (auto sink = copySink(mSynthesizedPacketSink)) sink(packetId, std::move(payload), serializationMode);
}

void WindowsNativeCaptureEvents::emitDimensionTransition(int32_t targetDimensionId) {
    if (auto sink = copySink(mDimensionTransitionSink)) sink(targetDimensionId);
}

void WindowsNativeCaptureEvents::emitMemorySound(
    std::string_view soundName,
    char const*      data,
    std::size_t      dataSize,
    bool             is3D,
    float            minDistance,
    float            maxDistance,
    float            volume,
    float            pitch,
    bool             useLegacyMaxDistance,
    bool             isTTS
) {
    if (auto sink = copySink(mMemorySoundSink)) {
        sink(soundName, data, dataSize, is3D, minDistance, maxDistance, volume, pitch, useLegacyMaxDistance, isTTS);
    }
}

void WindowsNativeCaptureEvents::onCompletedChunk(ChunkPos const& pos, Dimension const& dimension) {
    if (mState.load() != State::Active) return;
    if (auto* terrain = mTerrainCapture.load()) terrain->recordCompletedChunk(pos, dimension);
}

void WindowsNativeCaptureEvents::onReceivedPacket(Packet const& packet, std::string_view payload) try {
    auto const id       = packet.getId();
    auto const packetId = static_cast<uint16_t>(id);
    if (mState.load() != State::Inactive) {
        if (auto* snapshot = mSnapshotState.load()) snapshot->markColumnsDirty(packet);
    }
    if (id == MinecraftPacketIds::AddActor || id == MinecraftPacketIds::AddItemActor) return;
    if (mState.load() != State::Active && !isPassivePacket(packetId)) return;

    if (id == MinecraftPacketIds::FullChunkData) {
        auto const& chunk       = static_cast<LevelChunkPacket const&>(packet);
        bool const  requestMode = [](auto const& pkt) {
            if constexpr (requires { pkt.mClientNeedsToRequestSubchunks; }) {
                return static_cast<bool>(pkt.mClientNeedsToRequestSubchunks);
            } else {
                return pkt.mClientRequestSubChunkLimit->has_value();
            }
        }(chunk);
        bool const cacheEnabled = static_cast<bool>(chunk.mCacheEnabled);
        if (!cacheEnabled) {
            auto const& pos     = *chunk.mPos;
            auto const  dimId   = game::compat::dimensionIdValue(*chunk.mDimensionId);
            auto*       terrain = mTerrainCapture.load();
            if (!requestMode) {
                if (terrain) terrain->trackPendingPortableChunk(dimId, pos);
                if (auto* snapshot = mSnapshotState.load()) snapshot->markColumnDirty(pos);
                return;
            }
            if (terrain) terrain->erasePendingPortableChunk(dimId, pos);
        }
    } else if (id == MinecraftPacketIds::ChangeDimension) {
        auto const& change = static_cast<ChangeDimensionPacket const&>(packet);
        emitDimensionTransition(game::compat::dimensionIdValue(*change.mDimensionId));
    }

    auto* runtime = mRuntime.load();
    if (!runtime) return;
    auto bytes = payload.empty() ? serialize(packet) : std::string(payload);
    if (id == MinecraftPacketIds::UpdateBlock || id == MinecraftPacketIds::UpdateBlockSynced
        || id == MinecraftPacketIds::UpdateSubChunkBlocks) {
        if (auto level = game::clientLevel(); level && !level->blockNetworkIdsAreHashes()) {
            // Normalize a copy: the live dispatcher still needs the server's sequential IDs.
            auto                 portable = MinecraftPackets::createPacket(id);
            ReadOnlyBinaryStream input(bytes, false);
            if (!portable || !portable->read(input) || !input.ensureReadCompleted()) {
                ports::logWarn("Unable to decode {} for block network ID normalization", packetId);
            } else if (makeBlockNetworkIdsPortable(*portable, level->getBlockPalette())) {
                bytes = serialize(*portable);
            }
        }
    }
    runtime->emitObservedInboundPacket(
        ports::ObservedInboundPacket{packetId, std::move(bytes), extractSerializationMode(packet)}
    );
} catch (std::exception const& e) {
    ports::logWarn("Unable to capture inbound packet: {}", e.what());
}

void WindowsNativeCaptureEvents::onHandledPacket(Packet const& packet) try {
    if (mState.load() != State::Active) return;
    auto const id = packet.getId();
    if (id != MinecraftPacketIds::AddActor && id != MinecraftPacketIds::AddItemActor) return;
    auto const runtimeId = id == MinecraftPacketIds::AddActor
                             ? *static_cast<AddActorPacket const&>(packet).mRuntimeId
                             : *static_cast<AddItemActorPacket const&>(packet).mRuntimeId;
    auto       emit      = [this](Packet const& value) {
        emitSynthesizedPacket(static_cast<uint16_t>(value.getId()), serialize(value), extractSerializationMode(value));
    };
    auto  client      = game::clientInstance();
    auto* localPlayer = client ? client->getLocalPlayer() : nullptr;
    auto* actor       = localPlayer ? localPlayer->getLevel().getRuntimeEntity(runtimeId, false) : nullptr;
    if (!actor) {
        if (!hasNullEntityData(packet)) emit(packet);
        return;
    }

    auto spawnPacket = actor->tryCreateAddActorPacket();
    if (spawnPacket && !hasNullEntityData(*spawnPacket)) {
        syncAddActorPacketTransform(*spawnPacket, *actor);
        emit(*spawnPacket);
    } else if (!hasNullEntityData(packet)) {
        emit(packet);
    }
    if (actor->hasCategory(ActorCategory::Mob)) {
        packet::PlaybackSetEquipmentPacket equipment(*actor, runtimeId);
        for (auto const& item : equipment.createPackets()) {
            if (item) emit(*item);
        }
    }
} catch (std::exception const& e) {
    ports::logWarn("Unable to capture actor spawn: {}", e.what());
}

} // namespace playback::platform::windows::recording
