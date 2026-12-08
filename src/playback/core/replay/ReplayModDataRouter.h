#pragma once

#include "playback/core/format/ModDataCodec.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace playback::core::replay {

// Per-chunk mod data channel metadata resolved from a ModChannelDictEntry.
struct ChannelDescriptor {
    std::string name;
    uint32_t    kind{};
    uint32_t    version{};

    bool operator==(ChannelDescriptor const&) const = default;
};

// SDK-agnostic routed mod record ready for delivery to mod listeners.
struct RoutedModRecord {
    std::string          channelName;
    uint32_t             kind{};
    uint32_t             version{};
    int64_t              actorRuntimeId{};
    bool                 isLocalPlayer{false};
    std::vector<uint8_t> payload;

    bool operator==(RoutedModRecord const&) const = default;
};

// Maps per-chunk mod channel IDs to channel descriptors and resolves
// ModDataEntry / baseline records into SDK-agnostic RoutedModRecord values.
class ReplayModDataRouter {
public:
    void resetChunkDictionary() noexcept;
    void registerChannel(core::format::ModChannelDictEntry const& entry);

    [[nodiscard]] std::optional<ChannelDescriptor> findChannel(uint16_t channelId) const;
    [[nodiscard]] std::optional<RoutedModRecord>
    resolveRecord(core::format::ModDataEntry const& entry, int64_t recordedLocalActorId) const;
    [[nodiscard]] std::optional<RoutedModRecord>
    resolveBaseline(core::format::ModDataEntry const& entry, int64_t recordedLocalActorId) const;
    [[nodiscard]] std::size_t channelCount() const noexcept;

private:
    std::unordered_map<uint16_t, ChannelDescriptor> mChannels;
};

} // namespace playback::core::replay
