#include "playback/core/format/ModDataCodec.h"

#include <cstddef>
#include <cstring>
#include <utility>

namespace playback::core::format {

namespace {

[[nodiscard]] uint64_t remainingBytes(ByteBuffer const& in) noexcept {
    auto const size = in.view().size();
    return in.mReadPointer <= size ? (size - in.mReadPointer) : 0;
}

} // namespace

void writeModChannelDict(ByteBuffer& out, std::span<ModChannelDictEntry const> entries) {
    out.writeUnsignedVarInt(static_cast<uint32_t>(entries.size()));
    for (auto const& entry : entries) {
        out.writeUnsignedVarInt(entry.channelId);
        out.writeByte(entry.kind);
        out.writeUnsignedVarInt(entry.version);
        out.writeString(entry.name);
    }
}

std::optional<std::vector<ModChannelDictEntry>> readModChannelDict(ByteBuffer& in) {
    auto const countRes = in.getUnsignedVarInt();
    if (!countRes) return std::nullopt;
    uint32_t const count = countRes.value();
    if (count > MaxModChannelDictEntries || count > remainingBytes(in)) {
        return std::nullopt;
    }

    std::vector<ModChannelDictEntry> entries;
    entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto const channelIdRes = in.getUnsignedVarInt();
        auto const kindRes      = in.getByte();
        auto const versionRes   = in.getUnsignedVarInt();
        auto       nameRes      = in.getString(MaxModChannelNameLength);
        if (!channelIdRes || !kindRes || !versionRes || !nameRes) {
            return std::nullopt;
        }
        uint32_t const rawChannelId = channelIdRes.value();
        uint8_t const  kind         = kindRes.value();
        if (rawChannelId == 0 || rawChannelId > 0xFFFFu || kind > MaxModChannelKind || nameRes.value().empty()) {
            return std::nullopt;
        }

        ModChannelDictEntry entry;
        entry.channelId = static_cast<uint16_t>(rawChannelId);
        entry.kind      = kind;
        entry.version   = versionRes.value();
        entry.name      = std::move(nameRes.value());
        entries.push_back(std::move(entry));
    }
    return entries;
}

void writeModData(ByteBuffer& out, ModDataEntry const& entry) {
    out.writeUnsignedVarInt(entry.channelId);
    out.writeBool(entry.isLocalPlayer);
    out.writeVarInt64(entry.actorRuntimeId);
    out.writeUnsignedVarInt(static_cast<uint32_t>(entry.payload.size()));
    if (!entry.payload.empty()) {
        out.write(entry.payload.data(), entry.payload.size());
    }
}

std::optional<ModDataEntry> readModData(ByteBuffer& in) {
    auto const channelIdRes = in.getUnsignedVarInt();
    auto const isLocalRes   = in.getBool();
    auto const actorIdRes   = in.getVarInt64();
    auto const sizeRes      = in.getUnsignedVarInt();
    if (!channelIdRes || !isLocalRes || !actorIdRes || !sizeRes) {
        return std::nullopt;
    }

    uint32_t const rawChannelId = channelIdRes.value();
    uint32_t const payloadSize  = sizeRes.value();
    if (rawChannelId == 0 || rawChannelId > 0xFFFFu || payloadSize > MaxModDataPayloadSize) {
        return std::nullopt;
    }

    auto const data = in.view();
    if (in.mReadPointer > data.size() || payloadSize > data.size() - in.mReadPointer) {
        return std::nullopt;
    }

    ModDataEntry entry;
    entry.channelId      = static_cast<uint16_t>(rawChannelId);
    entry.isLocalPlayer  = isLocalRes.value();
    entry.actorRuntimeId = actorIdRes.value();
    if (payloadSize > 0) {
        entry.payload.resize(payloadSize);
        std::memcpy(entry.payload.data(), data.data() + in.mReadPointer, payloadSize);
        in.mReadPointer += payloadSize;
    }
    return entry;
}

void writeModStateBaseline(ByteBuffer& out, std::span<ModDataEntry const> entries) {
    out.writeUnsignedVarInt(static_cast<uint32_t>(entries.size()));
    for (auto const& entry : entries) {
        writeModData(out, entry);
    }
}

std::optional<std::vector<ModDataEntry>> readModStateBaseline(ByteBuffer& in) {
    auto const countRes = in.getUnsignedVarInt();
    if (!countRes) return std::nullopt;
    uint32_t const count = countRes.value();
    if (count > MaxModBaselineEntries || count > remainingBytes(in)) {
        return std::nullopt;
    }

    std::vector<ModDataEntry> entries;
    entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto entry = readModData(in);
        if (!entry) return std::nullopt;
        entries.push_back(std::move(*entry));
    }
    return entries;
}

} // namespace playback::core::format
