#pragma once

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::core::format {

enum class PersistentPacketKind : std::uint8_t { Ignore, BlockUpdate, ItemUpdate };

[[nodiscard]] constexpr PersistentPacketKind classifyPersistentPacket(std::uint16_t packetId) noexcept {
    namespace PacketIds = protocol::PacketIds;
    switch (packetId) {
    case PacketIds::UpdateBlock:
    case PacketIds::UpdateBlockSynced:
    case PacketIds::UpdateSubChunkBlocks:
        return PersistentPacketKind::BlockUpdate;
    case PacketIds::PlayerEquipment:
    case PacketIds::MobArmorEquipment:
        return PersistentPacketKind::ItemUpdate;
    default:
        return PersistentPacketKind::Ignore;
    }
}

struct PersistentSectionPlan {
    std::int16_t absoluteY{};
    std::int8_t  offsetY{};
    bool         allAir{};
};

[[nodiscard]] constexpr std::optional<PersistentSectionPlan> planPersistentSection(
    std::int64_t x,
    std::int64_t y,
    std::int64_t z,
    std::int32_t columnX,
    std::int32_t columnZ,
    std::int32_t minY,
    std::int32_t maxY,
    bool         success,
    bool         allAir,
    bool         duplicate
) noexcept {
    if (x != columnX || z != columnZ || duplicate || (!success && !allAir)) return std::nullopt;
    if (y < minY || y >= maxY || !std::in_range<std::int16_t>(y)) return std::nullopt;
    auto const offsetY = y - minY;
    if (!std::in_range<std::int8_t>(offsetY)) return std::nullopt;
    return PersistentSectionPlan{static_cast<std::int16_t>(y), static_cast<std::int8_t>(offsetY), allAir};
}

[[nodiscard]] constexpr bool persistentSectionBytesValid(bool allAir, std::string_view bytes) noexcept {
    return allAir || !bytes.empty();
}

struct PersistentSubChunkData {
    int8_t      offsetX{0};
    int8_t      offsetY{0};
    int8_t      offsetZ{0};
    bool        allAir{false};
    std::string serializedSubChunk;
    int8_t      heightMapType{0}; // 0=NoData, 1=HasData, 2=AllTooHigh, 3=AllTooLow
    std::string heightMapBytes;   // 256 raw bytes when heightMapType == 1, empty otherwise

    bool operator==(PersistentSubChunkData const&) const = default;
};

[[nodiscard]] constexpr int8_t normalizeHeightMapType(int rawType, bool hasData) noexcept {
    if (rawType < 0 || rawType > 3) return 0;
    if (rawType == 1 && !hasData) return 0;
    return static_cast<int8_t>(rawType);
}

struct PersistentChunkColumn {
    static constexpr int32_t FormatVersion = 1;

    int32_t                             chunkX{0};
    int32_t                             chunkZ{0};
    int32_t                             dimensionId{0};
    int32_t                             minimumSubChunkY{0};
    std::string                         biomesAndBorders;
    std::vector<PersistentSubChunkData> subChunks;

    bool operator==(PersistentChunkColumn const&) const = default;
};

[[nodiscard]] constexpr bool persistentUsesSignedBlockY(std::int32_t version) noexcept {
    return version >= 944;
}

[[nodiscard]] constexpr bool persistentBlockBatchValid(std::size_t count, std::optional<std::size_t> remaining) noexcept {
    return count <= 4096 && (!remaining || count <= *remaining / 7);
}

enum class PersistentRuntimeLookup : std::uint8_t { PaletteHash, Sequential, ScanHash, Skip };

[[nodiscard]] constexpr PersistentRuntimeLookup planPersistentRuntimeLookup(
    bool          hashed,
    bool          hashModeKnown,
    std::uint32_t id,
    std::size_t   count,
    bool          paletteTried,
    bool          sequentialTried,
    bool          canScan
) noexcept {
    using Lookup = PersistentRuntimeLookup;
    if (!paletteTried && (hashed || !hashModeKnown)) return Lookup::PaletteHash;
    if (!sequentialTried && !hashed && id < count) return Lookup::Sequential;
    // Packet normalization can replace a sequential ID with a portable hash.
    return canScan && count > 0 ? Lookup::ScanHash : Lookup::Skip;
}

[[nodiscard]] constexpr bool persistentBlockRecordable(bool resolved, std::string_view nbt) noexcept {
    return resolved && !nbt.empty();
}

enum class PersistentBlockPreflightAction : std::uint8_t {
    Proceed,
    FailInvalidLayer,
    FailOutOfHeight,
    DeferMissingChunk,
    SkipIdempotent,
};

[[nodiscard]] constexpr PersistentBlockPreflightAction preflightPersistentBlockUpdate(
    std::uint32_t layer,
    std::int32_t  y,
    std::int32_t  minY,
    std::int32_t  maxY,
    bool          chunkLoaded,
    bool          matchesExisting
) noexcept {
    using Action = PersistentBlockPreflightAction;
    if (layer > 1) return Action::FailInvalidLayer;
    if (y < minY || y >= maxY) return Action::FailOutOfHeight;
    if (!chunkLoaded) return Action::DeferMissingChunk;
    return matchesExisting ? Action::SkipIdempotent : Action::Proceed;
}

struct PersistentBlockBatchCounts {
    std::size_t applied{};
    std::size_t idempotent{};
    std::size_t failed{};
};

[[nodiscard]] constexpr std::size_t effectiveAppliedBlockCount(PersistentBlockBatchCounts c) noexcept {
    return c.applied + c.idempotent;
}

enum class BlockNbtVersionAction : std::uint8_t { Keep, Patch, Defer, Fail };

struct BlockNbtVersionPlan {
    BlockNbtVersionAction action{BlockNbtVersionAction::Fail};
    std::int32_t          targetVersion{};
};

[[nodiscard]] constexpr BlockNbtVersionPlan planBlockNbtVersion(
    bool                        validCompound,
    bool                        hasVersionKey,
    std::optional<std::int32_t> encodedVersion,
    std::optional<std::int32_t> existingVersion,
    std::optional<std::int32_t> paletteVersion
) noexcept {
    if (!validCompound || (hasVersionKey && !encodedVersion)) {
        return {BlockNbtVersionAction::Fail, 0};
    }
    if (hasVersionKey) return {BlockNbtVersionAction::Keep, *encodedVersion};
    if (existingVersion) return {BlockNbtVersionAction::Patch, *existingVersion};
    if (paletteVersion) return {BlockNbtVersionAction::Patch, *paletteVersion};
    return {BlockNbtVersionAction::Defer, 0};
}

struct PersistentBlockUpdateEntry {
    int32_t     x{0};
    int32_t     y{0};
    int32_t     z{0};
    uint32_t    layer{0};
    std::string blockNbt; // Binary little-endian CompoundTag from Block::mSerializationId->toBinaryNbt(true)

    bool operator==(PersistentBlockUpdateEntry const&) const = default;
};

struct PersistentBlockUpdates {
    static constexpr int32_t FormatVersion = 1;

    int32_t                                 dimensionId{0};
    std::vector<PersistentBlockUpdateEntry> entries;

    bool operator==(PersistentBlockUpdates const&) const = default;
};

enum class PersistentItemSlotKind : uint8_t {
    MainHand   = 0,
    Offhand    = 1,
    ArmorHead  = 2,
    ArmorChest = 3,
    ArmorLegs  = 4,
    ArmorFeet  = 5,
    ArmorBody  = 6,
};

inline constexpr std::array<PersistentItemSlotKind, 5> kPersistentArmorSlots{
    PersistentItemSlotKind::ArmorHead,
    PersistentItemSlotKind::ArmorChest,
    PersistentItemSlotKind::ArmorLegs,
    PersistentItemSlotKind::ArmorFeet,
    PersistentItemSlotKind::ArmorBody,
};

enum class PersistentItemCaptureAction : std::uint8_t { EmitEmpty, EmitNonEmpty, Invalid };

[[nodiscard]] constexpr PersistentItemCaptureAction
planPersistentItemCapture(bool sourceNonEmpty, std::string_view nbt) noexcept {
    using Action = PersistentItemCaptureAction;
    if (!sourceNonEmpty) return Action::EmitEmpty;
    return nbt.empty() ? Action::Invalid : Action::EmitNonEmpty;
}

[[nodiscard]] constexpr std::optional<PersistentItemSlotKind>
mapEquipmentContainerToPersistentSlot(std::uint8_t containerId) noexcept {
    if (containerId == 0) return PersistentItemSlotKind::MainHand;
    if (containerId == 119) return PersistentItemSlotKind::Offhand;
    return std::nullopt;
}

enum class PersistentItemDecodeMode : std::uint8_t { ClearEmpty, DecodeNonEmpty, InvalidMissingNbt };

[[nodiscard]] constexpr PersistentItemDecodeMode
planPersistentItemDecode(bool wasNonEmpty, bool hasNonEmptyNbt) noexcept {
    if (!wasNonEmpty) return PersistentItemDecodeMode::ClearEmpty;
    return hasNonEmptyNbt ? PersistentItemDecodeMode::DecodeNonEmpty : PersistentItemDecodeMode::InvalidMissingNbt;
}

struct PersistentItemUpdateEntry {
    int64_t                actorUniqueId{0};
    uint64_t               actorRuntimeId{0};
    PersistentItemSlotKind slot{PersistentItemSlotKind::MainHand};
    bool                   wasNonEmpty{false};
    std::string itemNbt; // Binary little-endian CompoundTag from ItemStackBase::save(...) -> toBinaryNbt(true)

    bool operator==(PersistentItemUpdateEntry const&) const = default;
};

struct PersistentItemUpdates {
    static constexpr int32_t FormatVersion = 1;

    std::vector<PersistentItemUpdateEntry> entries;

    bool operator==(PersistentItemUpdates const&) const = default;
};

namespace detail {

inline constexpr uint32_t MaxBlobBytes          = 16u * 1024u * 1024u;
inline constexpr uint32_t MaxNbtBytes           = 1u * 1024u * 1024u;
inline constexpr uint32_t MaxSubChunksPerColumn = 256u;
inline constexpr uint32_t MaxHeightMapBytes     = 256u;
inline constexpr uint32_t MaxUpdateEntries      = 1000000u;

inline void writeBytes(ByteBuffer& out, std::string_view bytes) {
    out.writeUnsignedInt(static_cast<uint32_t>(bytes.size()));
    out.write(bytes.data(), bytes.size());
}

inline bool readBytes(ByteBuffer& in, std::string& out, uint32_t maxBytes) {
    auto const lenRes = in.getUnsignedInt();
    if (!lenRes) return false;
    uint32_t const len  = lenRes.value();
    auto const     view = in.view();
    if (len > maxBytes || in.mReadPointer > view.size() || len > view.size() - in.mReadPointer) {
        return false;
    }
    out.assign(view.data() + in.mReadPointer, len);
    in.mReadPointer += len;
    return true;
}

[[nodiscard]] inline uint64_t remainingBytes(ByteBuffer const& in) noexcept {
    auto const size = in.view().size();
    return in.mReadPointer <= size ? (size - in.mReadPointer) : 0;
}

} // namespace detail

[[nodiscard]] inline std::string encodePersistentChunkColumn(PersistentChunkColumn const& col) {
    ByteBuffer out;
    out.writeVarInt(PersistentChunkColumn::FormatVersion);
    out.writeVarInt(col.chunkX);
    out.writeVarInt(col.chunkZ);
    out.writeVarInt(col.dimensionId);
    out.writeVarInt(col.minimumSubChunkY);
    detail::writeBytes(out, col.biomesAndBorders);
    out.writeUnsignedVarInt(static_cast<uint32_t>(col.subChunks.size()));
    for (auto const& sub : col.subChunks) {
        out.writeByte(static_cast<uint8_t>(sub.offsetX));
        out.writeByte(static_cast<uint8_t>(sub.offsetY));
        out.writeByte(static_cast<uint8_t>(sub.offsetZ));
        out.writeBool(sub.allAir);
        detail::writeBytes(out, sub.serializedSubChunk);
        out.writeByte(static_cast<uint8_t>(sub.heightMapType));
        if (sub.heightMapType == 1) {
            detail::writeBytes(out, sub.heightMapBytes);
        }
    }
    return std::move(out.mBuffer);
}

[[nodiscard]] inline std::optional<PersistentChunkColumn> decodePersistentChunkColumn(std::string_view data) {
    ByteBuffer in(data);
    auto const version = in.getVarInt();
    if (!version || version.value() != PersistentChunkColumn::FormatVersion) {
        return std::nullopt;
    }

    PersistentChunkColumn col;
    auto const            chunkX           = in.getVarInt();
    auto const            chunkZ           = in.getVarInt();
    auto const            dimensionId      = in.getVarInt();
    auto const            minimumSubChunkY = in.getVarInt();
    if (!chunkX || !chunkZ || !dimensionId || !minimumSubChunkY) {
        return std::nullopt;
    }
    col.chunkX           = chunkX.value();
    col.chunkZ           = chunkZ.value();
    col.dimensionId      = dimensionId.value();
    col.minimumSubChunkY = minimumSubChunkY.value();

    if (!detail::readBytes(in, col.biomesAndBorders, detail::MaxBlobBytes)) {
        return std::nullopt;
    }

    auto const subChunkCountRes = in.getUnsignedVarInt();
    if (!subChunkCountRes) {
        return std::nullopt;
    }
    uint32_t const subChunkCount = subChunkCountRes.value();
    if (subChunkCount > detail::MaxSubChunksPerColumn || subChunkCount > detail::remainingBytes(in)) {
        return std::nullopt;
    }

    col.subChunks.reserve(subChunkCount);
    for (uint32_t i = 0; i < subChunkCount; ++i) {
        PersistentSubChunkData sub;
        auto const             ox     = in.getByte();
        auto const             oy     = in.getByte();
        auto const             oz     = in.getByte();
        auto const             allAir = in.getBool();
        if (!ox || !oy || !oz || !allAir) {
            return std::nullopt;
        }
        sub.offsetX = static_cast<int8_t>(ox.value());
        sub.offsetY = static_cast<int8_t>(oy.value());
        sub.offsetZ = static_cast<int8_t>(oz.value());
        sub.allAir  = allAir.value();

        if (!detail::readBytes(in, sub.serializedSubChunk, detail::MaxBlobBytes)) {
            return std::nullopt;
        }

        auto const heightMapTypeRes = in.getByte();
        if (!heightMapTypeRes) {
            return std::nullopt;
        }
        sub.heightMapType = static_cast<int8_t>(heightMapTypeRes.value());
        if (sub.heightMapType < 0 || sub.heightMapType > 3) {
            return std::nullopt;
        }
        if (sub.heightMapType == 1) {
            if (!detail::readBytes(in, sub.heightMapBytes, detail::MaxHeightMapBytes)) {
                return std::nullopt;
            }
        }
        col.subChunks.push_back(std::move(sub));
    }

    if (in.mReadPointer != data.size()) {
        return std::nullopt;
    }
    return col;
}

inline void writePersistentBlockUpdates(ByteBuffer& out, PersistentBlockUpdates const& updates) {
    out.writeVarInt(PersistentBlockUpdates::FormatVersion);
    out.writeVarInt(updates.dimensionId);
    out.writeUnsignedVarInt(static_cast<uint32_t>(updates.entries.size()));
    for (auto const& entry : updates.entries) {
        out.writeVarInt(entry.x);
        out.writeVarInt(entry.y);
        out.writeVarInt(entry.z);
        out.writeUnsignedVarInt(entry.layer);
        detail::writeBytes(out, entry.blockNbt);
    }
}

[[nodiscard]] inline std::optional<PersistentBlockUpdates> readPersistentBlockUpdates(ByteBuffer& in) {
    auto const version = in.getVarInt();
    if (!version || version.value() != PersistentBlockUpdates::FormatVersion) {
        return std::nullopt;
    }
    auto const dimensionId = in.getVarInt();
    auto const countRes    = in.getUnsignedVarInt();
    if (!dimensionId || !countRes) {
        return std::nullopt;
    }
    uint32_t const count = countRes.value();
    if (count > detail::MaxUpdateEntries || count > detail::remainingBytes(in)) {
        return std::nullopt;
    }

    PersistentBlockUpdates updates;
    updates.dimensionId = dimensionId.value();
    updates.entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        PersistentBlockUpdateEntry entry;
        auto const                 x     = in.getVarInt();
        auto const                 y     = in.getVarInt();
        auto const                 z     = in.getVarInt();
        auto const                 layer = in.getUnsignedVarInt();
        if (!x || !y || !z || !layer) {
            return std::nullopt;
        }
        entry.x     = x.value();
        entry.y     = y.value();
        entry.z     = z.value();
        entry.layer = layer.value();
        if (!detail::readBytes(in, entry.blockNbt, detail::MaxNbtBytes)) {
            return std::nullopt;
        }
        updates.entries.push_back(std::move(entry));
    }
    return updates;
}

inline void writePersistentItemUpdates(ByteBuffer& out, PersistentItemUpdates const& updates) {
    out.writeVarInt(PersistentItemUpdates::FormatVersion);
    out.writeUnsignedVarInt(static_cast<uint32_t>(updates.entries.size()));
    for (auto const& entry : updates.entries) {
        out.writeVarInt64(entry.actorUniqueId);
        out.writeUnsignedVarInt64(entry.actorRuntimeId);
        out.writeByte(static_cast<uint8_t>(entry.slot));
        out.writeBool(entry.wasNonEmpty);
        detail::writeBytes(out, entry.itemNbt);
    }
}

[[nodiscard]] inline std::optional<PersistentItemUpdates> readPersistentItemUpdates(ByteBuffer& in) {
    auto const version  = in.getVarInt();
    auto const countRes = in.getUnsignedVarInt();
    if (!version || version.value() != PersistentItemUpdates::FormatVersion || !countRes) {
        return std::nullopt;
    }
    uint32_t const count = countRes.value();
    if (count > detail::MaxUpdateEntries || count > detail::remainingBytes(in)) {
        return std::nullopt;
    }

    PersistentItemUpdates updates;
    updates.entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        PersistentItemUpdateEntry entry;
        auto const                uniqueId    = in.getVarInt64();
        auto const                runtimeId   = in.getUnsignedVarInt64();
        auto const                slotRaw     = in.getByte();
        auto const                wasNonEmpty = in.getBool();
        if (!uniqueId || !runtimeId || !slotRaw || !wasNonEmpty) {
            return std::nullopt;
        }
        if (slotRaw.value() > static_cast<uint8_t>(PersistentItemSlotKind::ArmorBody)) {
            return std::nullopt;
        }
        entry.actorUniqueId  = uniqueId.value();
        entry.actorRuntimeId = runtimeId.value();
        entry.slot           = static_cast<PersistentItemSlotKind>(slotRaw.value());
        entry.wasNonEmpty    = wasNonEmpty.value();
        if (!detail::readBytes(in, entry.itemNbt, detail::MaxNbtBytes)) {
            return std::nullopt;
        }
        updates.entries.push_back(std::move(entry));
    }
    return updates;
}

} // namespace playback::core::format
