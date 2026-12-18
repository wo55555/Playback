#include "playback/platform/android/mc/RuntimeInternal.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/platform/android/runtime/AndroidNativePacketCodec.h"
#include "playback/platform/android/runtime/AndroidNativePacketRemap.h"

#include <algorithm>
#include <array>
#include <set>

namespace playback::platform::android {
using namespace detail;
namespace {
namespace ids = core::protocol::PacketIds;
using Coord   = std::pair<int32_t, int32_t>;

AndroidGameRuntime::RawSharedPtr
snapshotChunk(void* ci, AndroidGameAnchors const& a, int32_t dim, int32_t x, int32_t z) {
    if (!isSanePtr(ci) || dim < 0 || a.dimensionChunkSourceOff < 0 || !isCodePtrInImage(a.ciGetLevelVa, a)) return {};
    auto* level = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci);
    if (!isSanePtr(level)) return {};
    auto lookup = reinterpret_cast<GetDimensionFn>(
        resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a)
    );
    if (!lookup) return {};
    auto ref = lookup(level, dim);
    if (!isSanePtr(ref.ptr)) return {};
    auto* source = readField<void*>(ref.ptr, a.dimensionChunkSourceOff);
    if (!isSanePtr(source)) return {};
    auto               fetch = reinterpret_cast<GetExistingChunkFn>(resolveInstanceVtableFn(
        source,
        a.networkChunkSourceGetExistingChunkSlot,
        a.networkChunkSourceGetExistingChunkVa,
        a
    ));
    ChunkPosData const pos{x, z};
    return fetch ? fetch(source, &pos) : AndroidGameRuntime::RawSharedPtr{};
}

struct SnapshotOutput {
    McBinaryStream     stream{};
    McVarIntDataOutput output;
    DeleteVoidFn       release;

    SnapshotOutput(AndroidGameAnchors const& a, void* freeFn)
    : output{reinterpret_cast<void const*>(mc::stripTag(a.vtableVarIntDataOutput)), &stream},
      release(reinterpret_cast<DeleteVoidFn>(freeFn)) {
        stream.vptr    = mc::stripTag(a.vtableBinaryStream);
        stream.mBuffer = &stream.mOwnedBuffer;
    }
    ~SnapshotOutput() {
        auto const& words = stream.mOwnedBuffer.words;
        if ((words[0] & 1u) && isSaneAddr(words[2])) release(reinterpret_cast<void*>(words[2]));
    }
    std::string take() {
        if (stream.mHasOverflowed) return {};
        return extractAndFreeMcPacketBuffer(stream.mOwnedBuffer, reinterpret_cast<void*>(release));
    }
};

} // namespace

bool AndroidGameRuntime::hasWorldSnapshotBinding() const noexcept {
    return !mStopping.load() && !mDetourAnchors.worldSnapshotAnchorError() && mcDeleteFn() && mcNewFn()
        && isPacketCodecReady() && hasRegistryBinding();
}

std::vector<Coord>
AndroidGameRuntime::enumerateLoadedChunkColumns(int32_t dim, int32_t cx, int32_t cz, int32_t radius) const {
    if (!isOnGameThread() || !hasChunkSourceBinding()) return {};
    std::set<Coord> candidates;
    {
        std::lock_guard lock(mObservedChunksMutex);
        auto            it = mObservedChunks.find(dim);
        if (it != mObservedChunks.end()) candidates = it->second;
    }
    std::vector<Coord> result;
    auto               probe = [&](int64_t x, int64_t z) {
        if (!std::in_range<int32_t>(x) || !std::in_range<int32_t>(z)) return;
        Coord key{static_cast<int32_t>(x), static_cast<int32_t>(z)};
        candidates.erase(key);
        if (hasResidentChunk(dim, key.first, key.second)) result.push_back(key);
    };
    probe(cx, cz);
    radius = std::clamp(radius, 0, 12);
    for (int64_t r = 1; r <= radius; ++r) {
        for (int64_t i = -r; i < r; ++i) probe(cx + i, cz - r);
        for (int64_t i = -r; i < r; ++i) probe(cx + r, cz + i);
        for (int64_t i = -r; i < r; ++i) probe(cx - i, cz + r);
        for (int64_t i = -r; i < r; ++i) probe(cx - r, cz - i);
    }
    for (auto key : candidates)
        if (hasResidentChunk(dim, key.first, key.second)) result.push_back(key);
    auto distance = [=](Coord key) {
        double dx = double(key.first) - cx;
        double dz = double(key.second) - cz;
        return dx * dx + dz * dz;
    };
    std::stable_sort(result.begin(), result.end(), [&](Coord lhs, Coord rhs) { return distance(lhs) < distance(rhs); });
    return result;
}

std::optional<game::SerializedPacketData>
AndroidGameRuntime::serializeLiveLevelChunkPacket(int32_t dim, int32_t x, int32_t z) const {
    if (!isOnGameThread() || !hasWorldSnapshotBinding() || !mcDeleteFn()) return {};
    auto const&       a = mDetourAnchors;
    ScopedMcSharedPtr chunk(snapshotChunk(mClientInstance.load(), a, dim, x, z));
    if (!isSanePtr(chunk.sp.ptr) || !isCodePtrInImage(a.levelChunkSerializeBiomesVa, a)
        || !isCodePtrInImage(a.levelChunkSerializeBorderBlocksVa, a))
        return {};
    SnapshotOutput out(a, mcDeleteFn());
    reinterpret_cast<LevelChunkSerializeBiomesFn>(mc::stripTag(a.levelChunkSerializeBiomesVa))(
        chunk.sp.ptr,
        &out.output
    );
    bool borders =
        reinterpret_cast<LevelChunkSerializeBorderBlocksFn>(mc::stripTag(a.levelChunkSerializeBorderBlocksVa))(
            chunk.sp.ptr,
            &out.output
        );
    auto bytes = out.take();
    if (bytes.empty()) return {};
    if (!borders) bytes.push_back('\0');

    if (a.packets.subChunkIsCerealLayout || a.packets.levelChunkClientReqLimitHasValOff >= 0) {
        // Let the native codec handle version-specific optional fields and cache metadata.
        core::format::PersistentChunkColumn column;
        column.chunkX           = x;
        column.chunkZ           = z;
        column.dimensionId      = dim;
        column.biomesAndBorders = std::move(bytes);
        auto encoded            = AndroidNativePacketCodec{}.encodePersistentChunkPackets(column);
        if (encoded.levelChunkPayload.empty()) return {};
        return game::SerializedPacketData{ids::FullChunkData, std::move(encoded.levelChunkPayload)};
    }
    core::format::ByteBuffer packet;
    packet.writeVarInt(x);
    packet.writeVarInt(z);
    packet.writeVarInt(dim);
    packet.writeUnsignedVarInt(UINT32_MAX - 1u); // Request mode with an explicit limit.
    packet.writeByte(0xff);                      // Little-endian uint16_t 0xffff (native request limit -1).
    packet.writeByte(0xff);
    packet.writeBool(false);
    packet.writeString(bytes);
    return game::SerializedPacketData{ids::FullChunkData, std::move(packet.mBuffer)};
}

std::vector<game::SerializedPacketData>
AndroidGameRuntime::serializeLiveSubChunkPackets(int32_t dim, int32_t x, int32_t z) const {
    if (!isOnGameThread() || !hasWorldSnapshotBinding() || !mcDeleteFn()) return {};
    auto const& a = mDetourAnchors;
    if (!isCodePtrInImage(a.subChunkIsPlaceHolderVa, a) || !isCodePtrInImage(a.subChunkSerializeVa, a)
        || !isCodePtrInImage(a.levelChunkPopulateHeightMapVa, a) || !isCodePtrInImage(a.levelChunkGetSubChunkVa, a))
        return {};
    ScopedMcSharedPtr chunk(snapshotChunk(mClientInstance.load(), a, dim, x, z));
    auto*             level = chunk.sp.ptr;
    if (!isSanePtr(level)) return {};
    auto [low, high]    = readDimensionHeightRange(dim);
    int32_t const first = low / 16, end = high / 16;
    if (first >= end || first < INT16_MIN || end > INT16_MAX || end - first > 128) return {};

    bool const serializeEntities = isCodePtrInImage(a.levelChunkSerializeSubChunkBlockEntitiesVa, a);
    // Without the serializer, only proceed if the block-entity list is known to be empty.
    if (!serializeEntities
        && (a.levelChunkBlockEntitiesOff < 0 || readField<void*>(level, a.levelChunkBlockEntitiesOff + 0x18)))
        return {};
    uint8_t const                         networkSaveContext = 1; // Android SaveContext is a borrowed mode byte.
    std::vector<ports::SubChunkEntryData> entries;
    for (int32_t y = first; y < end; ++y) {
        auto  absY = static_cast<int16_t>(y);
        auto* sub  = getLevelChunkSubChunk(level, absY);
        if (!sub || reinterpret_cast<SubChunkBoolFn>(mc::stripTag(a.subChunkIsPlaceHolderVa))(sub)) continue;
        SnapshotOutput out(a, mcDeleteFn());
        reinterpret_cast<SubChunkSerializeFn>(mc::stripTag(a.subChunkSerializeVa))(sub, &out.output, true);
        if (serializeEntities) {
            BlockPosData const pos{x, y, z};
            reinterpret_cast<
                LevelChunkSerializeSubChunkBlockEntitiesFn>(mc::stripTag(a.levelChunkSerializeSubChunkBlockEntitiesVa))(
                level,
                &out.output,
                &pos,
                &networkSaveContext
            );
        }
        auto& entry              = entries.emplace_back();
        entry.coord              = {dim, x, y, z};
        entry.result             = ports::kSubChunkResultSuccess;
        entry.serializedSubChunk = out.take();
        if (entry.serializedSubChunk->empty()) return {};
        SubChunkHeightMapBuffer maps{};
        reinterpret_cast<LevelChunkPopulateHeightMapFn>(mc::stripTag(a.levelChunkPopulateHeightMapVa))(
            level,
            absY,
            &maps
        );
        entry.heightMapType = maps.bytes[40];
        if (entry.heightMapType == 1) std::memcpy(entry.heightMapData.emplace().data(), maps.bytes + 41, 256);
        entry.renderHeightMapType = maps.bytes[298];
        if (entry.renderHeightMapType == 1)
            std::memcpy(entry.renderHeightMapData.emplace().data(), maps.bytes + 299, 256);
    }
    if (entries.empty()) return {};
    auto payload = AndroidNativePacketCodec{}.encodeSubChunkPacket(dim, x, first, z, entries);
    if (payload.empty()) return {};
    std::vector<game::SerializedPacketData> packets;
    packets.push_back({ids::SubChunkPacket, std::move(payload)});
    return packets;
}

std::optional<std::string>
AndroidGameRuntime::serializeLiveLocalPlayerPacket(game::LocalPlayerRemapData const& remap) const {
    if (!isOnGameThread() || !hasWorldSnapshotBinding()) return {};
    auto const& a  = mDetourAnchors;
    auto*       ci = mClientInstance.load();
    if (!isSanePtr(ci) || !isCodePtrInImage(a.ciGetLocalPlayerVa, a)) return {};
    auto* player = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    if (!isSanePtr(player)) return {};
    auto create = reinterpret_cast<ActorTryCreateAddActorPacketFn>(
        resolveInstanceVtableFn(player, a.actorTryCreateAddActorPacketSlot, 0, a)
    );
    if (!create) return {};
    RawUniquePtr raw = create(player);
    if (!isSanePtr(raw.ptr)) return {};
    auto destroy = reinterpret_cast<McDestructor>(resolveInstanceVtableFn(raw.ptr, 1, 0, a));
    if (!destroy) return {};
    McTagOwner packet(raw.ptr, destroy);
    if (getPacketId(packet.get(), a) != ids::AddPlayer) return {};
    ports::LocalPlayerRemapSpec spec;
    spec.sourceUniqueId  = remap.sourceUniqueId;
    spec.sourceRuntimeId = remap.sourceRuntimeId;
    if (remap.sourceUuid) spec.sourceUuid = std::to_array(remap.sourceUuid->bytes);
    spec.targetUniqueId  = remap.targetUniqueId;
    spec.targetRuntimeId = remap.targetRuntimeId;
    spec.targetUuid      = std::to_array(remap.targetUuid.bytes);
    if (spec.hasAnySource()) {
        auto status = remapNativePacketInPlaceStatus(
            ids::AddPlayer,
            static_cast<uint8_t*>(packet.get()),
            a.packets,
            spec,
            reinterpret_cast<McFreeFn>(mcDeleteFn())
        );
        if (status != ports::LocalPlayerRemapStatus::Remapped) return {};
    }
    auto payload = writeNativePacket(packet.get());
    if (payload.empty()) return {};
    return payload;
}

} // namespace playback::platform::android
