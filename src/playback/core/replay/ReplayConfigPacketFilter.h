#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playback::core::replay {

/// Decision produced by ReplayConfigPacketFilter for a snapshot configuration packet.
enum class ConfigPacketDecision : uint8_t { Apply, SkipDuplicate, SkipSnapshotSuppressed, SkipNonConfig };

/// Deduplicates replay configuration packets across chunk reloads and tracks unknown config packet IDs.
class ReplayConfigPacketFilter {
public:
    void reset() noexcept;

    void               setSkipCurrentSnapshotConfig(bool skip) noexcept;
    [[nodiscard]] bool skipCurrentSnapshotConfig() const noexcept;

    [[nodiscard]] ConfigPacketDecision evaluate(uint16_t packetId, std::string_view payload);
    void                               recordApplied(uint16_t packetId, std::string_view payload);
    void                               eraseApplied(uint16_t packetId) noexcept;
    [[nodiscard]] bool                 markUnknownSeen(uint16_t packetId);

    [[nodiscard]] std::size_t           appliedCount() const noexcept;
    [[nodiscard]] std::vector<uint16_t> unknownPacketIds() const;

private:
    bool                                   mSkipCurrentSnapshotConfig{false};
    std::unordered_map<uint16_t, uint64_t> mAppliedHashes;
    std::unordered_set<uint16_t>           mUnknownPacketIdSet;
    std::vector<uint16_t>                  mUnknownPacketIds;
};

} // namespace playback::core::replay
