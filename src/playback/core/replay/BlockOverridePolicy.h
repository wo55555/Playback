#pragma once

#include "playback/core/model/BlockOverride.h"
#include "playback/core/protocol/PacketIds.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::core::replay {

inline constexpr int32_t kSignedUpdateBlockYProtocolVersion = 944;

namespace detail {
inline thread_local uint32_t gInternalBlockWriteDepth = 0;

struct LocalBlockOverrideBus {
    std::mutex                                mutex;
    std::function<void(model::BlockOverrideEntry)> listener;
};

inline LocalBlockOverrideBus& localBlockOverrideBus() noexcept {
    static LocalBlockOverrideBus bus;
    return bus;
}
} // namespace detail

// True while the current thread is executing an internal replay/override block write.
[[nodiscard]] inline bool isInternalBlockWrite() noexcept { return detail::gInternalBlockWriteDepth > 0; }

using LocalBlockOverrideFn = std::function<void(model::BlockOverrideEntry)>;

inline void setLocalBlockOverrideListener(LocalBlockOverrideFn listener) {
    auto&           bus = detail::localBlockOverrideBus();
    std::lock_guard lock(bus.mutex);
    bus.listener = std::move(listener);
}

inline void notifyLocalBlockOverride(model::BlockOverrideEntry entry) {
    if (isInternalBlockWrite() || entry.canonical.empty()) return;
    LocalBlockOverrideFn listener;
    {
        auto&           bus = detail::localBlockOverrideBus();
        std::lock_guard lock(bus.mutex);
        listener = bus.listener;
    }
    if (listener) listener(std::move(entry));
}

// Marks internal replay/override block writes so platform BlockSource hooks can ignore them.
class ScopedInternalBlockWriteGuard {
public:
    ScopedInternalBlockWriteGuard() noexcept { ++detail::gInternalBlockWriteDepth; }
    ~ScopedInternalBlockWriteGuard() noexcept { --detail::gInternalBlockWriteDepth; }

    ScopedInternalBlockWriteGuard(ScopedInternalBlockWriteGuard const&)            = delete;
    ScopedInternalBlockWriteGuard& operator=(ScopedInternalBlockWriteGuard const&) = delete;
    ScopedInternalBlockWriteGuard(ScopedInternalBlockWriteGuard&&)                 = delete;
    ScopedInternalBlockWriteGuard& operator=(ScopedInternalBlockWriteGuard&&)      = delete;
};

struct UpdateBlockCoords {
    int32_t  x{0};
    int32_t  y{0};
    int32_t  z{0};
    uint32_t runtimeId{0};
    uint32_t layer{0};
};

struct SubChunkBlocksFilterResult {
    bool                 changed{false};
    bool                 suppressAll{false};
    std::vector<uint8_t> rewrittenPayload{};
};

namespace detail {

template <typename UInt>
[[nodiscard]] inline bool readVarUint(std::string_view& bytes, UInt& value) noexcept {
    value = 0;
    for (unsigned shift = 0; shift < sizeof(UInt) * 8; shift += 7) {
        if (bytes.empty()) return false;
        auto const b = static_cast<uint8_t>(bytes.front());
        bytes.remove_prefix(1);
        if ((b & 127u) > (~UInt{0} >> shift)) return false;
        value |= static_cast<UInt>(b & 127u) << shift;
        if ((b & 128u) == 0) return shift == 0 || b != 0;
    }
    return false;
}

[[nodiscard]] inline bool readVarInt(std::string_view& bytes, int32_t& value) noexcept {
    uint32_t raw = 0;
    if (!readVarUint(bytes, raw)) return false;
    value = static_cast<int32_t>(raw >> 1) ^ -static_cast<int32_t>(raw & 1u);
    return true;
}

inline void appendVarUint(std::vector<uint8_t>& out, uint32_t value) {
    do {
        auto byte = static_cast<uint8_t>(value & 0x7fu);
        value >>= 7;
        if (value != 0) byte |= 0x80u;
        out.push_back(byte);
    } while (value != 0);
}

inline void appendRawBytes(std::vector<uint8_t>& out, std::string_view bytes) {
    auto const* begin = reinterpret_cast<uint8_t const*>(bytes.data());
    out.insert(out.end(), begin, begin + bytes.size());
}

[[nodiscard]] inline std::string_view trimAsciiWhitespace(std::string_view text) noexcept {
    while (!text.empty()) {
        auto const ch = static_cast<unsigned char>(text.front());
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') break;
        text.remove_prefix(1);
    }
    while (!text.empty()) {
        auto const ch = static_cast<unsigned char>(text.back());
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') break;
        text.remove_suffix(1);
    }
    return text;
}

inline void appendLeU16(std::string& out, uint16_t value) {
    out.push_back(static_cast<char>(value & 0xffu));
    out.push_back(static_cast<char>((value >> 8) & 0xffu));
}

inline void appendLeI32(std::string& out, int32_t value) {
    auto const raw = static_cast<uint32_t>(value);
    out.push_back(static_cast<char>(raw & 0xffu));
    out.push_back(static_cast<char>((raw >> 8) & 0xffu));
    out.push_back(static_cast<char>((raw >> 16) & 0xffu));
    out.push_back(static_cast<char>((raw >> 24) & 0xffu));
}

[[nodiscard]] inline bool appendNbtStringPayload(std::string& out, std::string_view value) {
    if (value.size() > 0xffffu) return false;
    appendLeU16(out, static_cast<uint16_t>(value.size()));
    out.append(value);
    return true;
}

[[nodiscard]] inline bool appendNbtTagHeader(std::string& out, uint8_t tagType, std::string_view name) {
    out.push_back(static_cast<char>(tagType));
    return appendNbtStringPayload(out, name);
}

[[nodiscard]] inline bool readLeU8(std::string_view& bytes, uint8_t& value) noexcept {
    if (bytes.empty()) return false;
    value = static_cast<uint8_t>(bytes.front());
    bytes.remove_prefix(1u);
    return true;
}

[[nodiscard]] inline bool readLeU16(std::string_view& bytes, uint16_t& value) noexcept {
    if (bytes.size() < 2u) return false;
    value = static_cast<uint16_t>(
        static_cast<uint8_t>(bytes[0]) | (static_cast<uint16_t>(static_cast<uint8_t>(bytes[1])) << 8)
    );
    bytes.remove_prefix(2u);
    return true;
}

[[nodiscard]] inline bool readLeI32(std::string_view& bytes, int32_t& value) noexcept {
    if (bytes.size() < 4u) return false;
    uint32_t raw = 0;
    for (std::size_t i = 0; i < 4u; ++i) {
        raw |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[i])) << (i * 8u);
    }
    value = static_cast<int32_t>(raw);
    bytes.remove_prefix(4u);
    return true;
}

[[nodiscard]] inline bool skipBytes(std::string_view& bytes, std::size_t count) noexcept {
    if (bytes.size() < count) return false;
    bytes.remove_prefix(count);
    return true;
}

[[nodiscard]] inline bool readNbtStringPayload(std::string_view& bytes, std::string_view& value) noexcept {
    uint16_t len = 0;
    if (!readLeU16(bytes, len) || bytes.size() < len) return false;
    value = bytes.substr(0, len);
    bytes.remove_prefix(len);
    return true;
}

[[nodiscard]] inline bool skipNbtPayload(std::string_view& bytes, uint8_t tagType, uint32_t depth) noexcept {
    constexpr uint8_t  kTagEnd       = 0x00u;
    constexpr uint8_t  kTagByte      = 0x01u;
    constexpr uint8_t  kTagShort     = 0x02u;
    constexpr uint8_t  kTagInt       = 0x03u;
    constexpr uint8_t  kTagLong      = 0x04u;
    constexpr uint8_t  kTagFloat     = 0x05u;
    constexpr uint8_t  kTagDouble    = 0x06u;
    constexpr uint8_t  kTagByteArray = 0x07u;
    constexpr uint8_t  kTagString    = 0x08u;
    constexpr uint8_t  kTagList      = 0x09u;
    constexpr uint8_t  kTagCompound  = 0x0au;
    constexpr uint8_t  kTagIntArray  = 0x0bu;
    constexpr uint8_t  kTagLongArray = 0x0cu;
    constexpr uint32_t kMaxNbtDepth  = 8u;

    switch (tagType) {
    case kTagByte:
        return skipBytes(bytes, 1u);
    case kTagShort:
        return skipBytes(bytes, 2u);
    case kTagInt:
    case kTagFloat:
        return skipBytes(bytes, 4u);
    case kTagLong:
    case kTagDouble:
        return skipBytes(bytes, 8u);
    case kTagByteArray: {
        int32_t len = 0;
        if (!readLeI32(bytes, len) || len < 0) return false;
        return skipBytes(bytes, static_cast<std::size_t>(len));
    }
    case kTagString: {
        std::string_view ignored;
        return readNbtStringPayload(bytes, ignored);
    }
    case kTagList: {
        if (depth >= kMaxNbtDepth) return false;
        uint8_t elemType = 0;
        int32_t count    = 0;
        if (!readLeU8(bytes, elemType) || !readLeI32(bytes, count) || count < 0) return false;
        if (elemType == kTagEnd) return count == 0;
        if (static_cast<std::size_t>(count) > bytes.size()) return false;
        for (int32_t i = 0; i < count; ++i) {
            if (!skipNbtPayload(bytes, elemType, depth + 1u)) return false;
        }
        return true;
    }
    case kTagCompound: {
        if (depth >= kMaxNbtDepth) return false;
        while (true) {
            uint8_t childType = 0;
            if (!readLeU8(bytes, childType)) return false;
            if (childType == kTagEnd) return true;
            std::string_view childName;
            if (!readNbtStringPayload(bytes, childName)) return false;
            if (!skipNbtPayload(bytes, childType, depth + 1u)) return false;
        }
    }
    case kTagIntArray: {
        int32_t count = 0;
        if (!readLeI32(bytes, count) || count < 0) return false;
        auto const elemCount = static_cast<std::size_t>(count);
        if (elemCount > bytes.size() / 4u) return false;
        return skipBytes(bytes, elemCount * 4u);
    }
    case kTagLongArray: {
        int32_t count = 0;
        if (!readLeI32(bytes, count) || count < 0) return false;
        auto const elemCount = static_cast<std::size_t>(count);
        if (elemCount > bytes.size() / 8u) return false;
        return skipBytes(bytes, elemCount * 8u);
    }
    default:
        return false;
    }
}

[[nodiscard]] inline std::optional<int32_t> parseSignedDecimalInt32(std::string_view text) noexcept {
    if (text.empty()) return std::nullopt;
    bool leadingPlus = false;
    if (text.front() == '+') {
        if (text.size() == 1 || text[1] == '-' || text[1] == '+') return std::nullopt;
        text.remove_prefix(1);
        leadingPlus = true;
    }
    int32_t    value = 0;
    auto const [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (ec != std::errc{} || ptr != text.data() + text.size()) return std::nullopt;
    if (leadingPlus && value < 0) return std::nullopt;
    return value;
}

} // namespace detail

// Encodes a canonical block string (e.g. "minecraft:air" or "minecraft:oak_stairs[facing_direction=2,upside_down_bit=true]")
// into a Bedrock little-endian binary CompoundTag suitable for CompoundTag::fromBinaryNbt(data, true).
// Returns an empty string for empty or malformed inputs.
[[nodiscard]] inline std::string encodeCanonicalBlockNbt(std::string_view canonical) {
    constexpr uint8_t kTagEnd      = 0x00u;
    constexpr uint8_t kTagByte     = 0x01u;
    constexpr uint8_t kTagInt      = 0x03u;
    constexpr uint8_t kTagString   = 0x08u;
    constexpr uint8_t kTagCompound = 0x0au;

    auto const trimmed = detail::trimAsciiWhitespace(canonical);
    if (trimmed.empty()) return {};

    std::string_view name       = trimmed;
    std::string_view statesPart = {};
    if (auto const openPos = trimmed.find('['); openPos != std::string_view::npos) {
        auto const closePos = trimmed.rfind(']');
        if (closePos == std::string_view::npos || closePos < openPos || closePos + 1u != trimmed.size()) {
            return {};
        }
        name       = detail::trimAsciiWhitespace(trimmed.substr(0, openPos));
        statesPart = trimmed.substr(openPos + 1u, closePos - openPos - 1u);
    }
    if (name.empty()) return {};

    std::string out;
    out.reserve(32u + name.size() + statesPart.size());
    if (!detail::appendNbtTagHeader(out, kTagCompound, "")) return {};
    if (!detail::appendNbtTagHeader(out, kTagString, "name") || !detail::appendNbtStringPayload(out, name)) {
        return {};
    }
    if (!detail::appendNbtTagHeader(out, kTagCompound, "states")) return {};

    while (!statesPart.empty()) {
        auto const commaPos = statesPart.find(',');
        auto const rawPair  = commaPos == std::string_view::npos ? statesPart : statesPart.substr(0, commaPos);
        statesPart = commaPos == std::string_view::npos ? std::string_view{} : statesPart.substr(commaPos + 1u);

        auto const pair = detail::trimAsciiWhitespace(rawPair);
        if (pair.empty()) continue;

        auto const eqPos = pair.find('=');
        if (eqPos == std::string_view::npos) return {};
        auto const key = detail::trimAsciiWhitespace(pair.substr(0, eqPos));
        auto const val = detail::trimAsciiWhitespace(pair.substr(eqPos + 1u));
        if (key.empty()) return {};

        if (val == "true" || val == "false") {
            if (!detail::appendNbtTagHeader(out, kTagByte, key)) return {};
            out.push_back(static_cast<char>(val == "true" ? 1 : 0));
        } else if (auto const intVal = detail::parseSignedDecimalInt32(val)) {
            if (!detail::appendNbtTagHeader(out, kTagInt, key)) return {};
            detail::appendLeI32(out, *intVal);
        } else {
            if (!detail::appendNbtTagHeader(out, kTagString, key) || !detail::appendNbtStringPayload(out, val)) {
                return {};
            }
        }
    }

    out.push_back(static_cast<char>(kTagEnd)); // states
    out.push_back(static_cast<char>(kTagEnd)); // root
    return out;
}

// Decodes a Bedrock little-endian binary CompoundTag (matching encodeCanonicalBlockNbt)
// back into a canonical block string with lexicographically sorted state keys.
// Returns an empty string when "name" is missing/empty or the buffer is malformed/truncated.
[[nodiscard]] inline std::string decodeCanonicalBlockFromNbt(std::string_view binaryNbt) {
    constexpr uint8_t kTagEnd      = 0x00u;
    constexpr uint8_t kTagByte     = 0x01u;
    constexpr uint8_t kTagInt      = 0x03u;
    constexpr uint8_t kTagString   = 0x08u;
    constexpr uint8_t kTagCompound = 0x0au;

    std::string_view cursor  = binaryNbt;
    uint8_t          rootTag = 0;
    std::string_view rootKey;
    if (!detail::readLeU8(cursor, rootTag) || rootTag != kTagCompound) return {};
    if (!detail::readNbtStringPayload(cursor, rootKey)) return {};

    std::string_view                                  name;
    std::vector<std::pair<std::string_view, std::string>> states;

    while (true) {
        uint8_t tagType = 0;
        if (!detail::readLeU8(cursor, tagType)) return {};
        if (tagType == kTagEnd) break;

        std::string_view fieldName;
        if (!detail::readNbtStringPayload(cursor, fieldName)) return {};

        if (fieldName == "name") {
            if (tagType != kTagString || !detail::readNbtStringPayload(cursor, name)) return {};
        } else if (fieldName == "states") {
            if (tagType != kTagCompound) return {};
            states.clear();
            while (true) {
                uint8_t stateTag = 0;
                if (!detail::readLeU8(cursor, stateTag)) return {};
                if (stateTag == kTagEnd) break;

                std::string_view stateKey;
                if (!detail::readNbtStringPayload(cursor, stateKey)) return {};

                if (stateTag == kTagByte) {
                    uint8_t raw = 0;
                    if (!detail::readLeU8(cursor, raw)) return {};
                    states.emplace_back(stateKey, raw != 0 ? "true" : "false");
                } else if (stateTag == kTagInt) {
                    int32_t value = 0;
                    if (!detail::readLeI32(cursor, value)) return {};
                    states.emplace_back(stateKey, std::to_string(value));
                } else if (stateTag == kTagString) {
                    std::string_view value;
                    if (!detail::readNbtStringPayload(cursor, value)) return {};
                    states.emplace_back(stateKey, std::string(value));
                } else if (!detail::skipNbtPayload(cursor, stateTag, 2u)) {
                    return {};
                }
            }
        } else if (!detail::skipNbtPayload(cursor, tagType, 1u)) {
            return {};
        }
    }

    if (!cursor.empty() || name.empty()) return {};
    if (states.empty()) return std::string(name);

    std::sort(states.begin(), states.end(), [](auto const& a, auto const& b) { return a.first < b.first; });

    std::string out;
    out.reserve(name.size() + 2u + states.size() * 8u);
    out.append(name);
    out.push_back('[');
    for (std::size_t i = 0; i < states.size(); ++i) {
        if (i != 0u) out.push_back(',');
        out.append(states[i].first);
        out.push_back('=');
        out.append(states[i].second);
    }
    out.push_back(']');
    return out;
}

[[nodiscard]] inline std::optional<UpdateBlockCoords>
parseUpdateBlockCoords(uint16_t packetId, std::string_view payload, int32_t protocolVersion) noexcept {
    using namespace protocol::PacketIds;
    if (packetId != UpdateBlock && packetId != UpdateBlockSynced) {
        return std::nullopt;
    }

    UpdateBlockCoords coords{};
    if (!detail::readVarInt(payload, coords.x)) return std::nullopt;
    if (protocolVersion >= kSignedUpdateBlockYProtocolVersion) {
        if (!detail::readVarInt(payload, coords.y)) return std::nullopt;
    } else {
        uint32_t unsignedY = 0;
        if (!detail::readVarUint(payload, unsignedY)) return std::nullopt;
        coords.y = static_cast<int32_t>(unsignedY);
    }
    if (!detail::readVarInt(payload, coords.z)) return std::nullopt;

    uint32_t flags = 0;
    if (!detail::readVarUint(payload, coords.runtimeId)) return std::nullopt;
    if (!detail::readVarUint(payload, flags)) return std::nullopt;
    if (!detail::readVarUint(payload, coords.layer)) return std::nullopt;

    if (packetId == UpdateBlockSynced) {
        uint64_t entityUniqueId = 0;
        uint64_t updateType     = 0;
        if (!detail::readVarUint(payload, entityUniqueId)) return std::nullopt;
        if (!detail::readVarUint(payload, updateType)) return std::nullopt;
    }

    return coords;
}

[[nodiscard]] inline bool shouldSuppressRecordedBlockPacket(
    uint16_t                       packetId,
    std::string_view               payload,
    int32_t                        dim,
    int32_t                        protocolVersion,
    model::BlockOverrideSet const& overrides
) noexcept {
    if (overrides.isDefault()) return false;
    if (packetId != protocol::PacketIds::UpdateBlock && packetId != protocol::PacketIds::UpdateBlockSynced) {
        return false;
    }
    auto const coords = parseUpdateBlockCoords(packetId, payload, protocolVersion);
    if (!coords) return false;
    return overrides.find(dim, coords->x, coords->y, coords->z, coords->layer) != nullptr;
}

// Filters UpdateSubChunkBlocks (172) entries matching overrides for (dim, x, y, z, layer).
// Leaves SubChunkPacket (174), non-matching payloads, and malformed payloads untouched (fail-open).
[[nodiscard]] inline SubChunkBlocksFilterResult filterUpdateSubChunkBlocksPacket(
    uint16_t                       packetId,
    std::string_view               payload,
    int32_t                        dim,
    int32_t                        protocolVersion,
    model::BlockOverrideSet const& overrides
) {
    if (overrides.isDefault() || packetId != protocol::PacketIds::UpdateSubChunkBlocks) {
        return {};
    }

    constexpr uint32_t kMaxSubChunkBlockEntries = 4096u;
    std::string_view   cursor                   = payload;
    bool const         signedY                  = protocolVersion >= kSignedUpdateBlockYProtocolVersion;

    // Subchunk origin position (x, y, z).
    int32_t originCoord = 0;
    for (int i = 0; i < 3; ++i) {
        if (!detail::readVarInt(cursor, originCoord)) return {};
    }
    auto const header = payload.substr(0, payload.size() - cursor.size());

    std::vector<std::string_view> kept[2];
    bool                          droppedAny = false;
    for (uint32_t layer = 0; layer < 2; ++layer) {
        uint32_t count = 0;
        if (!detail::readVarUint(cursor, count)) return {};
        if (count > kMaxSubChunkBlockEntries || count > cursor.size() / 7u) return {};
        kept[layer].reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            auto const entryStart = cursor;
            int32_t    x          = 0;
            int32_t    y          = 0;
            int32_t    z          = 0;
            uint32_t   runtimeId  = 0;
            uint32_t   flags      = 0;
            uint64_t   actorId    = 0;
            uint64_t   transition = 0;
            if (!detail::readVarInt(cursor, x)) return {};
            if (signedY) {
                if (!detail::readVarInt(cursor, y)) return {};
            } else {
                uint32_t unsignedY = 0;
                if (!detail::readVarUint(cursor, unsignedY)) return {};
                y = static_cast<int32_t>(unsignedY);
            }
            if (!detail::readVarInt(cursor, z)) return {};
            if (!detail::readVarUint(cursor, runtimeId)) return {};
            if (!detail::readVarUint(cursor, flags)) return {};
            if (!detail::readVarUint(cursor, actorId)) return {};
            if (!detail::readVarUint(cursor, transition)) return {};

            auto const entryBytes = entryStart.substr(0, entryStart.size() - cursor.size());
            if (overrides.find(dim, x, y, z, layer) != nullptr) {
                droppedAny = true;
            } else {
                kept[layer].push_back(entryBytes);
            }
        }
    }

    if (!cursor.empty()) return {};
    if (!droppedAny) return {};

    if (kept[0].empty() && kept[1].empty()) {
        return {.changed = true, .suppressAll = true, .rewrittenPayload = {}};
    }

    std::size_t estimatedSize = header.size() + 10u;
    for (auto const& layerEntries : kept) {
        for (auto const entry : layerEntries) estimatedSize += entry.size();
    }

    std::vector<uint8_t> out;
    out.reserve(estimatedSize);
    detail::appendRawBytes(out, header);
    for (auto const& layerEntries : kept) {
        detail::appendVarUint(out, static_cast<uint32_t>(layerEntries.size()));
        for (auto const entry : layerEntries) {
            detail::appendRawBytes(out, entry);
        }
    }
    return {.changed = true, .suppressAll = false, .rewrittenPayload = std::move(out)};
}

} // namespace playback::core::replay
