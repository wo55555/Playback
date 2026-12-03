#include "playback/integration/ModDataCodec.h"

#include <cstring>
#include <string_view>
#include <utility>

namespace playback::integration {

namespace {

[[nodiscard]] size_t remainingBytes(std::span<uint8_t const> in, size_t offset) noexcept {
    return offset <= in.size() ? (in.size() - offset) : 0;
}

void writeByte(std::vector<uint8_t>& out, uint8_t value) { out.push_back(value); }

void writeBool(std::vector<uint8_t>& out, bool value) { out.push_back(value ? 1u : 0u); }

void writeUnsignedVarInt(std::vector<uint8_t>& out, uint32_t value) {
    while ((value & ~0x7Fu) != 0) {
        out.push_back(static_cast<uint8_t>((value & 0x7Fu) | 0x80u));
        value >>= 7;
    }
    out.push_back(static_cast<uint8_t>(value));
}

void writeUnsignedVarInt64(std::vector<uint8_t>& out, uint64_t value) {
    while ((value & ~0x7Full) != 0) {
        out.push_back(static_cast<uint8_t>((value & 0x7Full) | 0x80ull));
        value >>= 7;
    }
    out.push_back(static_cast<uint8_t>(value));
}

void writeVarInt64(std::vector<uint8_t>& out, int64_t value) {
    uint64_t const zigzag = (static_cast<uint64_t>(value) << 1) ^ static_cast<uint64_t>(value >> 63);
    writeUnsignedVarInt64(out, zigzag);
}

void writeString(std::vector<uint8_t>& out, std::string_view value) {
    writeUnsignedVarInt(out, static_cast<uint32_t>(value.size()));
    if (!value.empty()) {
        auto const* bytes = reinterpret_cast<uint8_t const*>(value.data());
        out.insert(out.end(), bytes, bytes + value.size());
    }
}

[[nodiscard]] std::optional<uint8_t> readByte(std::span<uint8_t const> in, size_t& offset) noexcept {
    if (remainingBytes(in, offset) < 1) return std::nullopt;
    uint8_t const value = in[offset];
    ++offset;
    return value;
}

[[nodiscard]] std::optional<bool> readBool(std::span<uint8_t const> in, size_t& offset) noexcept {
    auto const byte = readByte(in, offset);
    if (!byte) return std::nullopt;
    return *byte != 0;
}

[[nodiscard]] std::optional<uint32_t> readUnsignedVarInt(std::span<uint8_t const> in, size_t& offset) noexcept {
    uint32_t value = 0;
    for (unsigned shift = 0; shift < 35; shift += 7) {
        if (remainingBytes(in, offset) < 1) return std::nullopt;
        uint8_t const byte = in[offset++];
        if (shift == 28 && (byte & 0xF0u) != 0) return std::nullopt;
        value |= static_cast<uint32_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            return value;
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<uint64_t> readUnsignedVarInt64(std::span<uint8_t const> in, size_t& offset) noexcept {
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 70; shift += 7) {
        if (remainingBytes(in, offset) < 1) return std::nullopt;
        uint8_t const byte = in[offset++];
        if (shift == 63 && (byte & 0xFEu) != 0) return std::nullopt;
        value |= static_cast<uint64_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            return value;
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<int64_t> readVarInt64(std::span<uint8_t const> in, size_t& offset) noexcept {
    auto const raw = readUnsignedVarInt64(in, offset);
    if (!raw) return std::nullopt;
    uint64_t const u = *raw;
    return static_cast<int64_t>((u >> 1) ^ (~(u & 1ull) + 1ull));
}

[[nodiscard]] std::optional<std::string>
readString(std::span<uint8_t const> in, size_t& offset, uint32_t maxLength) {
    auto const lenRes = readUnsignedVarInt(in, offset);
    if (!lenRes) return std::nullopt;
    uint32_t const length = *lenRes;
    if (length > maxLength || length > remainingBytes(in, offset)) {
        return std::nullopt;
    }
    std::string out(reinterpret_cast<char const*>(in.data() + offset), length);
    offset += length;
    return out;
}

} // namespace

void writeModChannelDict(std::vector<uint8_t>& out, std::span<ModChannelDictEntry const> entries) {
    writeUnsignedVarInt(out, static_cast<uint32_t>(entries.size()));
    for (auto const& entry : entries) {
        writeUnsignedVarInt(out, entry.channelId);
        writeByte(out, entry.kind);
        writeUnsignedVarInt(out, entry.version);
        writeString(out, entry.name);
    }
}

std::optional<std::vector<ModChannelDictEntry>> readModChannelDict(std::span<uint8_t const> in, size_t& offset) {
    auto const countRes = readUnsignedVarInt(in, offset);
    if (!countRes) return std::nullopt;
    uint32_t const count = *countRes;
    if (count > MaxModChannelDictEntries || count > remainingBytes(in, offset)) {
        return std::nullopt;
    }

    std::vector<ModChannelDictEntry> entries;
    entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto const channelIdRes = readUnsignedVarInt(in, offset);
        if (!channelIdRes) return std::nullopt;
        auto const kindRes = readByte(in, offset);
        if (!kindRes) return std::nullopt;
        auto const versionRes = readUnsignedVarInt(in, offset);
        if (!versionRes) return std::nullopt;
        auto nameRes = readString(in, offset, MaxModChannelNameLength);
        if (!nameRes) return std::nullopt;

        uint32_t const rawChannelId = *channelIdRes;
        uint8_t const  kind         = *kindRes;
        if (rawChannelId == 0 || rawChannelId > 0xFFFFu || kind > MaxModChannelKind || nameRes->empty()) {
            return std::nullopt;
        }

        ModChannelDictEntry entry;
        entry.channelId = static_cast<uint16_t>(rawChannelId);
        entry.kind      = kind;
        entry.version   = *versionRes;
        entry.name      = std::move(*nameRes);
        entries.push_back(std::move(entry));
    }
    return entries;
}

void writeModData(std::vector<uint8_t>& out, ModDataEntry const& entry) {
    writeUnsignedVarInt(out, entry.channelId);
    writeBool(out, entry.isLocalPlayer);
    writeVarInt64(out, entry.actorRuntimeId);
    writeUnsignedVarInt(out, static_cast<uint32_t>(entry.payload.size()));
    if (!entry.payload.empty()) {
        out.insert(out.end(), entry.payload.begin(), entry.payload.end());
    }
}

std::optional<ModDataEntry> readModData(std::span<uint8_t const> in, size_t& offset) {
    auto const channelIdRes = readUnsignedVarInt(in, offset);
    if (!channelIdRes) return std::nullopt;
    auto const isLocalRes = readBool(in, offset);
    if (!isLocalRes) return std::nullopt;
    auto const actorIdRes = readVarInt64(in, offset);
    if (!actorIdRes) return std::nullopt;
    auto const sizeRes = readUnsignedVarInt(in, offset);
    if (!sizeRes) return std::nullopt;

    uint32_t const rawChannelId = *channelIdRes;
    uint32_t const payloadSize  = *sizeRes;
    if (rawChannelId == 0 || rawChannelId > 0xFFFFu || payloadSize > MaxModDataPayloadSize) {
        return std::nullopt;
    }

    if (payloadSize > remainingBytes(in, offset)) {
        return std::nullopt;
    }

    ModDataEntry entry;
    entry.channelId      = static_cast<uint16_t>(rawChannelId);
    entry.isLocalPlayer  = *isLocalRes;
    entry.actorRuntimeId = *actorIdRes;
    if (payloadSize > 0) {
        entry.payload.resize(payloadSize);
        std::memcpy(entry.payload.data(), in.data() + offset, payloadSize);
        offset += payloadSize;
    }
    return entry;
}

void writeModStateBaseline(std::vector<uint8_t>& out, std::span<ModDataEntry const> entries) {
    writeUnsignedVarInt(out, static_cast<uint32_t>(entries.size()));
    for (auto const& entry : entries) {
        writeModData(out, entry);
    }
}

std::optional<std::vector<ModDataEntry>> readModStateBaseline(std::span<uint8_t const> in, size_t& offset) {
    auto const countRes = readUnsignedVarInt(in, offset);
    if (!countRes) return std::nullopt;
    uint32_t const count = *countRes;
    if (count > MaxModBaselineEntries || count > remainingBytes(in, offset)) {
        return std::nullopt;
    }

    std::vector<ModDataEntry> entries;
    entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto entry = readModData(in, offset);
        if (!entry) return std::nullopt;
        entries.push_back(std::move(*entry));
    }
    return entries;
}

} // namespace playback::integration
