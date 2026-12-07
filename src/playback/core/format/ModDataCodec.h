#pragma once

#include "playback/core/format/ByteBuffer.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace playback::core::format {

inline constexpr uint32_t MaxModChannelNameLength  = 64u;
inline constexpr uint32_t MaxModDataPayloadSize    = 16384u;
inline constexpr uint8_t  MaxModChannelKind        = 1u;
inline constexpr uint32_t MaxModChannelDictEntries = 4096u;
inline constexpr uint32_t MaxModBaselineEntries    = 65536u;

struct ModChannelDictEntry {
    uint16_t    channelId{};
    uint8_t     kind{};
    uint32_t    version{};
    std::string name;

    bool operator==(ModChannelDictEntry const&) const = default;
};

struct ModDataEntry {
    uint16_t             channelId{};
    bool                 isLocalPlayer{};
    int64_t              actorRuntimeId{};
    std::vector<uint8_t> payload;

    bool operator==(ModDataEntry const&) const = default;
};

void writeModChannelDict(ByteBuffer& out, std::span<ModChannelDictEntry const> entries);
[[nodiscard]] std::optional<std::vector<ModChannelDictEntry>> readModChannelDict(ByteBuffer& in);

void writeModStateBaseline(ByteBuffer& out, std::span<ModDataEntry const> entries);
[[nodiscard]] std::optional<std::vector<ModDataEntry>> readModStateBaseline(ByteBuffer& in);

void                                      writeModData(ByteBuffer& out, ModDataEntry const& entry);
[[nodiscard]] std::optional<ModDataEntry> readModData(ByteBuffer& in);

} // namespace playback::core::format
