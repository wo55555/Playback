#include "playback/platform/android/mc/RuntimeInternal.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/PacketModels.h"
#include "playback/platform/android/runtime/AndroidNativePacketCodec.h"

#include <algorithm>
#include <array>

namespace playback::platform::android {
using namespace detail;
namespace {
namespace ids = core::protocol::PacketIds;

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

void populateInlineHeightMaps(
    void* level, int16_t absY, AndroidGameAnchors const& a, core::protocol::SubChunkEntryData& entry
) {
    auto const sub = inlineSubChunk(level, absY, a);
    if (!sub.ptr || a.levelChunkHeightMapOff < 0) return;
    auto const base = static_cast<uint16_t>(sub.index << 4);
    auto const* mainSrc = reinterpret_cast<uint16_t const*>(static_cast<uint8_t const*>(level) + a.levelChunkHeightMapOff);
    using Heights = std::array<int8_t, 256>;
    auto convert = [base](uint16_t const* src, Heights& bytes) -> uint8_t {
        bool allAbove = true, allBelow = true;
        for (size_t i = 0; i < bytes.size(); ++i) {
            auto const h = static_cast<int16_t>(static_cast<uint16_t>(src[i] - base));
            allAbove     = allAbove && h > 15;
            allBelow     = allBelow && h < 0;
            bytes[i]     = static_cast<int8_t>(std::clamp<int>(h, -1, 16));
        }
        return allAbove ? 2 : (allBelow ? 3 : 1);
    };
    Heights main{}, render{};
    entry.heightMapType       = convert(mainSrc, main);
    entry.renderHeightMapType = convert(mainSrc + 256, render);
    if (entry.heightMapType == 1) entry.heightMapData.emplace(main);
    if (entry.renderHeightMapType == 1) {
        if (render == main) entry.renderHeightMapType = 4;
        else entry.renderHeightMapData.emplace(render);
    }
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

std::optional<game::Packet> AndroidGameRuntime::serializeLiveLevelChunkPacket(int32_t dim, int32_t x, int32_t z) const {
    if (!isOnGameThread() || !hasWorldSnapshotBinding() || !mcDeleteFn()) return {};
    auto const&       a = mDetourAnchors;
    ScopedMcSharedPtr chunk(snapshotChunk(mClientInstance.load(), a, dim, x, z));
    if (!isSanePtr(chunk.sp.ptr) || !isCodePtrInImage(a.levelChunkSerializeBiomesVa, a)
        || !isCodePtrInImage(a.levelChunkSerializeBorderBlocksVa, a))
        return {};
    SnapshotOutput out(a, mcDeleteFn());
    auto serializeBiomes = reinterpret_cast<LevelChunkSerializeBiomesFn>(mc::stripTag(a.levelChunkSerializeBiomesVa));
    if (a.levelChunkSerializeBiomesIsClosure) {
        // The pre-1.26.40 closure reads the captured LevelChunk* at +8.
        struct BiomesClosure {
            void* vptr;
            void* chunk;
        } closure{nullptr, chunk.sp.ptr};
        serializeBiomes(&closure, &out.output);
    } else {
        serializeBiomes(chunk.sp.ptr, &out.output);
    }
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
        return game::Packet{ids::FullChunkData, std::move(encoded.levelChunkPayload)};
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
    return game::Packet{ids::FullChunkData, std::move(packet.mBuffer)};
}

std::vector<game::Packet> AndroidGameRuntime::serializeLiveSubChunkPackets(int32_t dim, int32_t x, int32_t z) const {
    if (!isOnGameThread() || !hasWorldSnapshotBinding() || !mcDeleteFn()) return {};
    auto const& a = mDetourAnchors;
    if (!subChunkAccessReady(a) || !subChunkSerializationReady(a)) return {};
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
    uint8_t const networkSaveContext = 1; // Android SaveContext is a borrowed mode byte.
    std::vector<core::protocol::SubChunkEntryData> entries;
    for (int32_t y = first; y < end; ++y) {
        auto  absY = static_cast<int16_t>(y);
        auto* sub  = getLevelChunkSubChunk(level, absY);
        if (!sub || isSubChunkPlaceHolder(sub)) continue;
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
        entry.result             = core::protocol::kSubChunkResultSuccess;
        entry.serializedSubChunk = out.take();
        if (entry.serializedSubChunk->empty()) return {};
        if (!isCodePtrInImage(a.levelChunkPopulateHeightMapVa, a)) {
            populateInlineHeightMaps(level, absY, a, entry);
            continue;
        }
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
    std::vector<game::Packet> packets;
    packets.push_back({ids::SubChunkPacket, std::move(payload)});
    return packets;
}

} // namespace playback::platform::android
